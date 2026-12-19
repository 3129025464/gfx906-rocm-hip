// Compiled with the raw PAL 792 header profile in Pal57DeviceProbe.cpp. The C table
// deliberately exposes handles and observed GPU VAs instead of C++ PAL objects.
#include <atomic>
#include <shared_mutex>

#ifdef STRATA_PAL792_STAGED_VRAM
#include "StagedCopy.h"
#endif

extern "C" NTSYSAPI BOOLEAN NTAPI RtlDllShutdownInProgress(void);
#pragma comment(lib, "ntdll.lib")

namespace {
struct OwnedPalObject {
    void* storage{};
    void* object{};
    DestroyCall destroy{};

    void reset() {
        if (object) destroy(object);
        if (storage) VirtualFree(storage, 0, MEM_RELEASE);
        *this = {};
    }
};

struct ResourceBuffer {
    OwnedPalObject native;
    MemoryCalls mapping;
    uint64_t gpu_va{}, requested{}, visible_charge{};
    uint32_t device_index{};
    uint32_t references{1};
    bool resident{};
};
using AddResidency = Pal::Result (*)(Pal::IDevice*, Pal::uint32, const Pal::GpuMemoryRef*, Pal::IQueue*, Pal::uint32);
using DropResidency = Pal::Result (*)(Pal::IDevice*, Pal::uint32, Pal::IGpuMemory* const*, Pal::IQueue*);
struct ResourceDevice {
    Pal::IDevice* device{};
    DeviceCalls calls;
    Pal792DeviceInfo info{};
    Pal792ComputeProperties compute{};
    OwnedPalObject queue;
    OwnedPalObject command_allocator, command_buffer, fence;
    FencedQueueCalls submission;
    ResourceBuffer scratch;
#ifdef STRATA_PAL792_HSA_MODULES
    ResourceBuffer module_args;
    ResourceBuffer private_scratch; // One ring for the one fenced PAL compute queue on this adapter.
    void* mapped_module_args{};
#endif
#ifdef STRATA_PAL792_STAGED_VRAM
    ResourceBuffer staging;
#endif
    uint64_t visible_client_bytes{};
    AddResidency add{};
    DropResidency drop{};
    bool initialized{};
};
struct ResourceState {
    std::shared_mutex lock;
    std::atomic<bool> quarantined{false};
#ifdef STRATA_PAL792_HSA_MODULES
    // Acquired under a shared registry lock, one adapter per kernel launch.
    std::array<std::mutex, Pal::MaxDevices> module_submission_locks{};
#endif
    uint64_t next_id = 1;
    Pal792Session session{};
    Pal::IPlatform* platform{};
    void* platform_storage{};
    uint32_t count{};
    std::array<ResourceDevice, Pal::MaxDevices> devices{};
    std::map<Pal792Buffer, ResourceBuffer> buffers;
#ifdef STRATA_PAL792_NATIVE_HOST
    // One host range, with a separate GPU mapping for each adapter. The session lock serializes reuse.
    void* transfer_pages{};
    std::array<uint64_t, Pal::MaxDevices> transfer_va{};
#endif
};

ResourceState& GetResourceState() { static ResourceState state; return state; }

template<class Guard = std::lock_guard<std::shared_mutex>, class Op>
int WithResourceLock(Op&& operation) noexcept {
    // One PAL platform per runtime; no native calls in C++ static destruction.
    static_assert(sizeof(size_t) == sizeof(uint64_t));
    try {
        auto& state = GetResourceState();
        Guard guard(state.lock);
        if (state.quarantined.load()) return Pal792CompletionUnknown;
        try {
            return operation(state);
        } catch (const std::bad_alloc&) {
            return Pal792OutOfMemory;
        } catch (...) {
            // A timed-out submission can still be using every referenced object.
            state.quarantined.store(true);
            return Pal792CompletionUnknown;
        }
    } catch (...) { return Pal792OperationFailed; }
}

template<class Guard = std::lock_guard<std::shared_mutex>, class Op>
int WithSession(Pal792Session session, Op&& operation) noexcept {
    return WithResourceLock<Guard>([&](ResourceState& state) -> int {
        if (!session || state.session != session) return Pal792BadHandle;
        return operation(state);
    });
}

template<class Op> int ReleaseWithSession(Pal792Session session, Op&& operation) noexcept {
    // rocBLAS can unload HIP modules during process detach, when the dynamically
    // loaded PAL driver may already be shutting down.
    // Windows reclaims these resources at exit. FreeLibrary still needs normal cleanup.
    if (RtlDllShutdownInProgress()) return Pal792Ok;
    return WithSession(session, operation);
}

template<class QuerySize>
int CreateOwnedObject(ResourceDevice& dev, const void* info, QuerySize size_func,
                      DeviceCalls::CreateCall create, const rva::Pair& destroy_rva, OwnedPalObject& result, size_t* allocated_bytes = nullptr) {
    Pal::Result status = Pal::Result::ErrorUnknown;
    const size_t bytes = size_func(dev.device, info, &status);
    if (status != Pal::Result::Success || bytes < sizeof(void*) || bytes > 4 * 1024 * 1024) return Pal792OperationFailed;
    result.storage = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!result.storage) return Pal792OutOfMemory;
    if (create(dev.device, info, result.storage, &result.object) != Pal::Result::Success || !result.object) {
        if (result.object) throw SubmissionUnconfirmed{};
        result.reset();
        return Pal792OperationFailed;
    }
    const auto object = reinterpret_cast<uintptr_t>(result.object);
    const auto start = reinterpret_cast<uintptr_t>(result.storage);
    if (object < start || object - start > bytes - sizeof(void*)) throw SubmissionUnconfirmed{};
    const auto destroy = ReadObjectMethod(result.object, dev.calls.module, 0);
    if (!destroy_rva.Matches(dev.calls.module, destroy)) throw SubmissionUnconfirmed{};
    result.destroy = reinterpret_cast<DestroyCall>(destroy);
    if (allocated_bytes) *allocated_bytes = bytes;
    return Pal792Ok;
}

void ReleaseCommands(ResourceDevice& dev) {
    dev.fence.reset();
    dev.command_buffer.reset();
    dev.command_allocator.reset();
    dev.submission = {};
}

int InitializeCommands(ResourceDevice& dev, uint32_t ordinal) {
    const auto factory = ReadFenceFactory(*dev.device, dev.calls.module);
    if (!factory.create) return Pal792OperationFailed;
    const LegacyCmdAllocatorCreateInfo allocator{};
    int status = CreateOwnedObject(dev, &allocator, dev.calls.get_cmd_allocator_size, dev.calls.create_cmd_allocator,
                                   rva::DestroyCmdAllocator, dev.command_allocator);
    if (status) return status;
    size_t cmd_bytes = 0;
    const LegacyCmdBufferCreateInfo buffer{dev.command_allocator.object};
    status = CreateOwnedObject(dev, &buffer, dev.calls.get_cmd_buffer_size, dev.calls.create_cmd_buffer,
                               rva::DestroyCmdBuffer, dev.command_buffer, &cmd_bytes);
    if (status) return status;
    const LegacyFenceCreateInfo fence{};
    const auto get_fence_size = [&](const Pal::IDevice* device, const void*, Pal::Result* result) {
        const auto bytes = factory.size(device, result);
        return bytes == 0x28 ? bytes : size_t{0};
    };
    status = CreateOwnedObject(dev, &fence, get_fence_size, factory.create, rva::DestroyFence, dev.fence);
    if (status) return status;
    dev.submission = ReadQueueCalls(*dev.device, dev.command_buffer.object, cmd_bytes, dev.queue.object,
                                    ordinal, dev.calls.module);
    return dev.submission.dispatch ? Pal792Ok : Pal792OperationFailed;
}

int SubmitResource(ResourceDevice& dev, uint32_t ordinal, const KernelMemory& memory) {
    // The caller owns the registry exclusively, or holds it shared with this adapter's
    // submission lock. SubmitFenced waits before its command buffer and scratch are reused.
    if (!dev.submission.dispatch) {
        const int status = InitializeCommands(dev, ordinal);
        if (status) { ReleaseCommands(dev); return status; }
    }
    if (SubmitFenced(*dev.device, ordinal, dev.submission, dev.queue.object, dev.command_buffer.object,
                     dev.fence.object, &memory)) return Pal792Ok;
    ReleaseCommands(dev);
    return Pal792OperationFailed;
}

void DropBuffer(ResourceDevice& dev, ResourceBuffer& buffer) {
    if (buffer.resident) {
        auto* object = static_cast<Pal::IGpuMemory*>(buffer.native.object);
        if (dev.drop(dev.device, 1, &object, static_cast<Pal::IQueue*>(dev.queue.object)) != Pal::Result::Success)
            throw SubmissionUnconfirmed{};
    }
    dev.visible_client_bytes -= buffer.visible_charge;
    buffer.native.reset();
    buffer = {};
}

constexpr uint64_t BufferAlignment = 64 * 1024;
enum class BufferUsage { Client, PrivateScratch };
int CreateBuffer(ResourceDevice& dev, uint32_t ordinal, uint64_t requested, ResourceBuffer& buffer,
                 Pal::GpuHeap heap = Pal::GpuHeapLocal, BufferUsage usage = BufferUsage::Client) {
    constexpr uint64_t alignment = BufferAlignment;
    const uint64_t capacity = heap == Pal::GpuHeapLocal ? dev.info.cpu_visible_local_bytes : dev.info.invisible_local_bytes;
    if (!requested) return Pal792BadArgument;
    if (requested > capacity || requested > UINT64_MAX - (alignment - 1))
        return Pal792OutOfMemory;
    LegacyGpuMemoryCreateInfo info{};
#ifdef STRATA_PAL792_HIP_SVM_ADDRESS_RANGE
    // HIP pointers from different adapters share one process-wide address map.
    // PAL Resource::CreateSvm uses this range for coarse-grained device memory.
    if (usage == BufferUsage::Client) info.va_range = static_cast<uint32_t>(Pal::VaRange::Svm);
    // ROCclr Resource::Scratch uses GPU-local memory, 64 KiB alignment and default GPU VA.
#endif
    info.heaps[0] = heap;
    info.size = (requested + alignment - 1) & ~(alignment - 1);
    if (info.size > capacity) return Pal792OutOfMemory;
    const auto status = CreateOwnedObject(dev, &info, dev.calls.get_gpu_memory_size,
                                         dev.calls.create_gpu_memory, rva::DestroyGpuMemory, buffer.native);
    if (status != Pal792Ok) return status;
    std::array<uint64_t, 3> descriptor{};
    std::memcpy(descriptor.data(), static_cast<const std::byte*>(buffer.native.object) + 8, sizeof(descriptor));
    const auto [gpu_va, physical_size, client_size] = descriptor;
    constexpr uint64_t address_limit = 1ULL << 48;
    const bool cpu_mapped = (heap == Pal::GpuHeapLocal && usage == BufferUsage::Client);
    if (cpu_mapped) buffer.mapping = ReadMemoryCalls(buffer.native.object, ordinal, dev.calls.module);
    if ((cpu_mapped && !buffer.mapping.map) || !gpu_va || gpu_va % alignment ||
        client_size != info.size || physical_size < client_size || physical_size % alignment ||
        physical_size > capacity || gpu_va >= address_limit || physical_size > address_limit - gpu_va) {
        DropBuffer(dev, buffer);
        return Pal792OperationFailed;
    }
    Pal::GpuMemoryRef ref{};
    ref.pGpuMemory = static_cast<Pal::IGpuMemory*>(buffer.native.object);
    if (dev.add(dev.device, 1, &ref, static_cast<Pal::IQueue*>(dev.queue.object),
                Pal::GpuMemoryRefCantTrim) != Pal::Result::Success) {
        DropBuffer(dev, buffer);
        return Pal792OperationFailed;
    }
    buffer.resident = true;
    buffer.gpu_va = gpu_va;
    buffer.requested = requested;
    buffer.device_index = ordinal;
    return Pal792Ok;
}

int InitializeResourceDevice(ResourceDevice& dev, uint32_t ordinal) {
    if (!dev.device || !ReadDeviceCalls(*dev.device, dev.calls) ||
        !ProbeDevice(*dev.device, ordinal, dev.initialized)) return Pal792OperationFailed;
    LegacyDeviceProperties props{};
    std::array<Pal::GpuMemoryHeapProperties, Pal::GpuHeapCount> heaps{};
    if (dev.calls.get_properties(dev.device, props.bytes.data()) != Pal::Result::Success ||
        dev.calls.get_memory_heaps(dev.device, heaps.data()) != Pal::Result::Success) return Pal792OperationFailed;
    dev.info = {props.Read<uint32_t>(0), props.Read<uint32_t>(4), props.Read<uint32_t>(8),
                props.Read<uint32_t>(0x38), props.Read<uint32_t>(0xa78), props.Read<uint32_t>(0xa74),
                heaps[Pal::GpuHeapLocal].physicalSize, heaps[Pal::GpuHeapInvisible].physicalSize};
    // Windows 23.Q4 PAL GetProperties, after device finalization. The driver stores
    // shaderCore.numAvailableCus as a uint32 and performance.maxGpuClock as a float in MHz.
    constexpr size_t available_cus_offset = 0x958;
    constexpr size_t engine_clock_offset = 0x8b8;
    static_assert(available_cus_offset + sizeof(uint32_t) <= LegacyDevicePropertiesSize);
    static_assert(engine_clock_offset + sizeof(float) <= LegacyDevicePropertiesSize);
    dev.compute.available_cus = props.Read<uint32_t>(available_cus_offset);
    const float clock_mhz = props.Read<float>(engine_clock_offset);
    if (clock_mhz >= 1.0f && clock_mhz <= INT32_MAX / 1000) {
        dev.compute.max_engine_clock_mhz = static_cast<uint32_t>(clock_mhz);
    }
    const auto add = ReadObjectMethod(dev.device, dev.calls.module, 0x98);
    const auto drop = ReadObjectMethod(dev.device, dev.calls.module, 0xa0);
    if (!rva::AddGpuMemoryReferences.Matches(dev.calls.module, add) || !rva::RemoveGpuMemoryReferences.Matches(dev.calls.module, drop)) return Pal792OperationFailed;
    dev.add = reinterpret_cast<AddResidency>(add);
    dev.drop = reinterpret_cast<DropResidency>(drop);
    const LegacyQueueCreateInfo queue{};
    const auto status = CreateOwnedObject(dev, &queue, dev.calls.get_queue_size, dev.calls.create_queue,
                                         rva::DestroyQueue, dev.queue);
    if (status != Pal792Ok) return status;
    return ProbeQueueIdle(dev.queue.object, ordinal, dev.calls.module) ? Pal792Ok : Pal792OperationFailed;
}

#ifdef STRATA_PAL792_HSA_MODULES
void ClearPrograms(ResourceState& state);
#endif
void ShutdownResources(ResourceState& state) {
#ifdef STRATA_PAL792_HSA_MODULES
    ClearPrograms(state);
#endif
    for (auto& item : state.buffers) DropBuffer(state.devices[item.second.device_index], item.second);
    state.buffers.clear();
#ifdef STRATA_PAL792_NATIVE_HOST
    // Release the backing pages only after both registered GPU views have been destroyed.
    if (state.transfer_pages) VirtualFree(state.transfer_pages, 0, MEM_RELEASE);
    state.transfer_pages = nullptr;
    state.transfer_va.fill(0);
#endif
    for (uint32_t i = 0; i < state.count; ++i) {
        auto& dev = state.devices[i];
#ifdef STRATA_PAL792_STAGED_VRAM
        DropBuffer(dev, dev.staging);
#endif
#ifdef STRATA_PAL792_HSA_MODULES
        if (dev.mapped_module_args && dev.module_args.mapping.unmap(dev.module_args.native.object) != Pal::Result::Success)
            throw SubmissionUnconfirmed{};
        dev.mapped_module_args = nullptr;
        DropBuffer(dev, dev.module_args);
        DropBuffer(dev, dev.private_scratch);
#endif
        DropBuffer(dev, dev.scratch);
        ReleaseCommands(dev);
        dev.queue.reset();
    }
    // Every old device must release its multi-adapter SVM reservation before the
    // platform destroys any device, even if a later adapter failed initialization.
    for (uint32_t i = 0; i < state.count; ++i) {
        auto& dev = state.devices[i];
        if (dev.initialized && dev.calls.cleanup(dev.device) != Pal::Result::Success) throw SubmissionUnconfirmed{};
        dev = {};
    }
    if (state.platform) state.platform->Destroy();
    if (state.platform_storage) VirtualFree(state.platform_storage, 0, MEM_RELEASE);
    state.platform = nullptr;
    state.platform_storage = nullptr;
    state.count = 0;
    state.session = 0;
}

int OpenResources(Pal792Session* session, uint32_t* count) {
    if (!session || !count) return Pal792BadArgument;
    return WithResourceLock([&](ResourceState& state) -> int {
        if (state.session) return Pal792AlreadyOpen;
        if (!state.next_id) return Pal792OutOfMemory;
        const auto size = Pal::GetPlatformSize();
        if (size != 0x2cd0) return Pal792DriverUnavailable;
        state.platform_storage = VirtualAlloc(nullptr, size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!state.platform_storage) return Pal792OutOfMemory;
        Pal::PlatformCreateInfo info{};
        info.pSettingsPath = "OCL";
        info.flags.u32All = 0x49;
        info.clientApiId = Pal::ClientApi::Hip;
        info.maxSvmSize = 64 * GiB;
        if (Pal::CreatePlatform(info, state.platform_storage, &state.platform) != Pal::Result::Success || !state.platform) {
            ShutdownResources(state);
            return Pal792PlatformFailure;
        }
        std::array<Pal::IDevice*, Pal::MaxDevices> devices{};
        uint32_t n = 0;
        if (state.platform->EnumerateDevices(&n, devices.data()) != Pal::Result::Success || !n || n > devices.size()) {
            ShutdownResources(state);
            return Pal792DriverUnavailable;
        }
        state.count = n;
        for (uint32_t i = 0; i < n; ++i) {
            state.devices[i].device = devices[i];
            const auto status = InitializeResourceDevice(state.devices[i], i);
            if (status != Pal792Ok) { ShutdownResources(state); return status; }
        }
        state.session = state.next_id++;
        *session = state.session;
        *count = n;
        return Pal792Ok;
    });
}

int DescribeResource(Pal792Session session, uint32_t ordinal, Pal792DeviceInfo* out) {
    if (!out) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count) return Pal792BadDevice;
        *out = state.devices[ordinal].info;
        return Pal792Ok;
    });
}

int AllocateResource(Pal792Session session, uint32_t ordinal, uint64_t bytes, Pal792Buffer* out, uint64_t* gpu_va) {
    if (!out || !gpu_va || !bytes) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count) return Pal792BadDevice;
        if (!state.next_id) return Pal792OutOfMemory;
        const auto id = state.next_id++;
        const auto entry = state.buffers.try_emplace(id).first;
        auto& dev = state.devices[ordinal];
        auto heap = Pal::GpuHeapLocal;
#ifdef STRATA_PAL792_STAGED_VRAM
        // Reserve BAR space for mapped command buffers, loaded code and staging. Weights go to VRAM.
        const uint64_t visible_budget = dev.info.cpu_visible_local_bytes / 2;
        if (dev.info.invisible_local_bytes && (bytes >= 4 * 1024 * 1024 || dev.visible_client_bytes >= visible_budget ||
                bytes > visible_budget - dev.visible_client_bytes)) heap = Pal::GpuHeapInvisible;
#endif
        const int status = CreateBuffer(dev, ordinal, bytes, entry->second, heap);
        if (status != Pal792Ok) { state.buffers.erase(entry); return status; }
        if (heap == Pal::GpuHeapLocal) {
            entry->second.visible_charge = (bytes + BufferAlignment - 1) & ~(BufferAlignment - 1);
            dev.visible_client_bytes += entry->second.visible_charge;
        }
        *out = id;
        *gpu_va = entry->second.gpu_va;
        return Pal792Ok;
    });
}

template<bool Upload> using HostPointer = std::conditional_t<Upload, const void*, void*>;

template<bool Upload> int CopyMapped(ResourceBuffer& buf, uint64_t offset, HostPointer<Upload> host, uint64_t bytes) {
    void* address{};
    if (buf.mapping.map(buf.native.object, &address) != Pal::Result::Success) return Pal792OperationFailed;
    auto* ptr = address ? static_cast<std::byte*>(address) + offset : nullptr;
    const bool mapped = IsWritableRange(ptr, bytes);
    if (mapped) {
        if constexpr (Upload) { std::memcpy(ptr, host, bytes); MemoryBarrier(); }
        else { MemoryBarrier(); std::memcpy(host, ptr, bytes); }
    }
    if (buf.mapping.unmap(buf.native.object) != Pal::Result::Success) throw SubmissionUnconfirmed{};
    return mapped ? Pal792Ok : Pal792OperationFailed;
}

#ifdef STRATA_PAL792_STAGED_VRAM
constexpr uint32_t StageBytes = 16 * 1024 * 1024;
static_assert(staged_copy::CodeVa + staged_copy::Code.size() <= KernelArgsOffset);
static_assert(staged_copy::DescriptorVa + staged_copy::Descriptor.size() <= staged_copy::CodeVa);

int CopyOnQueue(ResourceDevice& dev, uint32_t ordinal, uint64_t source, uint64_t destination, uint32_t bytes) {
    auto& scratch = dev.scratch;
    if (!scratch.resident) {
        const int rc = CreateBuffer(dev, ordinal, ProbeAllocationBytes, scratch);
        if (rc) return rc;
    }
    KernelDispatchPacket packet{};
    // Each lane handles one 16-byte block. The last wave checks its remaining bytes.
    const auto blocks = (bytes + 15u) / 16u;
    packet.workgroup_size_x = 64;
    packet.grid_size_x = (blocks + 63u) & ~63u;
    packet.kernel_object = scratch.gpu_va + staged_copy::DescriptorVa;
    packet.kernarg_address = scratch.gpu_va + KernelArgsOffset;
    const KernelArguments args{source, destination, bytes};
    void* address{};
    if (scratch.mapping.map(scratch.native.object, &address) != Pal::Result::Success) return Pal792OperationFailed;
    const bool valid = IsWritableRange(address, PacketOffset + sizeof(packet));
    if (valid) {
        auto* base = static_cast<std::byte*>(address);
        std::memcpy(base + staged_copy::DescriptorVa, staged_copy::Descriptor.data(), staged_copy::Descriptor.size());
        std::memcpy(base + staged_copy::CodeVa, staged_copy::Code.data(), staged_copy::Code.size());
        std::memset(base + KernelArgsOffset, 0, KernelArgsStorageSize);
        std::memcpy(base + KernelArgsOffset, &args, offsetof(KernelArguments, count) + sizeof(args.count));
        std::memcpy(base + PacketOffset, &packet, sizeof(packet));
        MemoryBarrier();
    }
    if (scratch.mapping.unmap(scratch.native.object) != Pal::Result::Success) throw SubmissionUnconfirmed{};
    if (!valid) return Pal792OperationFailed;
    const PreparedModuleDispatch dispatch{packet, staged_copy::Descriptor.data(), KernelArgsStorageSize};
    const KernelMemory submit{scratch.native.object, scratch.mapping, scratch.gpu_va, nullptr, nullptr, &dispatch};
    return SubmitResource(dev, ordinal, submit);
}

#ifdef STRATA_PAL792_NATIVE_HOST
bool MapTransferPages(ResourceState& state, uint32_t ordinal);

// The queue and the CPU alternate ownership of cacheable Windows pages under the session lock.
// Reading large ranges from CPU-mapped local VRAM otherwise traverses the PCIe BAR on the CPU.
template<bool Upload> int CopyWithTransferPages(ResourceState& state, ResourceBuffer& buf, uint64_t offset,
                                                HostPointer<Upload> host, uint64_t bytes) {
    auto* pages = static_cast<std::byte*>(state.transfer_pages);
    auto* host_bytes = static_cast<std::conditional_t<Upload, const std::byte*, std::byte*>>(host);
    auto& device = state.devices[buf.device_index];
    const auto mapped_va = state.transfer_va[buf.device_index];
    for (uint64_t done = 0; done < bytes;) {
        const auto count = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
        const auto device_va = buf.gpu_va + offset + done;
        if constexpr (Upload) {
            std::memcpy(pages, host_bytes + done, count);
            MemoryBarrier();
            const int status = CopyOnQueue(device, buf.device_index, mapped_va, device_va, count);
            if (status != Pal792Ok) return status;
        } else {
            const int status = CopyOnQueue(device, buf.device_index, device_va, mapped_va, count);
            if (status != Pal792Ok) return status;
            MemoryBarrier();
            std::memcpy(host_bytes + done, pages, count);
        }
        done += count;
    }
    return Pal792Ok;
}
#endif

template<bool Upload> int CopyViaStaging(ResourceDevice& dev, ResourceBuffer& buf, uint64_t offset,
                                         HostPointer<Upload> host, uint64_t bytes) {
    auto& stage = dev.staging;
    if (!stage.resident) {
        const int rc = CreateBuffer(dev, buf.device_index, StageBytes, stage);
        if (rc) return rc;
    }
    auto* host_bytes = static_cast<std::conditional_t<Upload, const std::byte*, std::byte*>>(host);
    for (uint64_t done = 0; done < bytes;) {
        const auto chunk = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
        const auto device_va = buf.gpu_va + offset + done;
        int status;
        if constexpr (Upload) {
            status = CopyMapped<true>(stage, 0, host_bytes + done, chunk);
            if (!status) status = CopyOnQueue(dev, buf.device_index, stage.gpu_va, device_va, chunk);
        } else {
            status = CopyOnQueue(dev, buf.device_index, device_va, stage.gpu_va, chunk);
            if (!status) status = CopyMapped<false>(stage, 0, host_bytes + done, chunk);
        }
        if (status) return status;
        done += chunk;
    }
    return Pal792Ok;
}
#endif

template<bool Upload> int CopyResource(Pal792Session session, Pal792Buffer id, uint64_t offset,
                                      HostPointer<Upload> host, uint64_t bytes) {
    if (!host && bytes) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        const auto entry = state.buffers.find(id);
        if (entry == state.buffers.end()) return Pal792BadHandle;
        auto& buf = entry->second;
        if (offset > buf.requested || bytes > buf.requested - offset) return Pal792BadArgument;
        if (!bytes) return Pal792Ok;
#ifdef STRATA_PAL792_STAGED_VRAM
#ifdef STRATA_PAL792_NATIVE_HOST
        // Small mapped accesses avoid a dispatch. Large readbacks avoid CPU reads over the BAR.
        if ((!buf.mapping.map || (!Upload && bytes >= 16 * 1024)) && MapTransferPages(state, buf.device_index))
            return CopyWithTransferPages<Upload>(state, buf, offset, host, bytes);
#endif
        if (!buf.mapping.map) return CopyViaStaging<Upload>(state.devices[buf.device_index], buf, offset, host, bytes);
#endif
        return CopyMapped<Upload>(buf, offset, host, bytes);
    });
}

int DispatchResource(Pal792Session session, Pal792Buffer input, Pal792Buffer output, uint32_t elements) {
    if (!elements || elements > ElementCount) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        const auto source = state.buffers.find(input), target = state.buffers.find(output);
        if (source == state.buffers.end() || target == state.buffers.end()) return Pal792BadHandle;
        const auto& src = source->second;
        const auto& dst = target->second;
        if (src.device_index != dst.device_index) return Pal792BadDevice;
        if (uint64_t(elements) * sizeof(float) > (std::min)(src.requested, dst.requested)) return Pal792BadArgument;
        auto& dev = state.devices[src.device_index];
        if (!dev.scratch.resident) {
            const int status = CreateBuffer(dev, src.device_index, ProbeAllocationBytes, dev.scratch);
            if (status != Pal792Ok) return status;
        }
        const DeviceBufferArguments bindings{src.gpu_va, dst.gpu_va, elements};
        const auto& scratch = dev.scratch;
        const KernelMemory kernel{scratch.native.object, scratch.mapping, scratch.gpu_va, nullptr, &bindings};
        return SubmitResource(dev, src.device_index, kernel);
    });
}

// A loaded module and each of its published HIP global views independently own the code allocation.
int ReleaseBufferLocked(ResourceState& state, Pal792Buffer id) {
    const auto it = state.buffers.find(id);
    if (it == state.buffers.end()) return Pal792BadHandle;
    if (--it->second.references == 0) {
        DropBuffer(state.devices[it->second.device_index], it->second);
        state.buffers.erase(it);
    }
    return Pal792Ok;
}
int ReleaseResource(Pal792Session session, Pal792Buffer id) {
    return ReleaseWithSession(session, [&](ResourceState& state) { return ReleaseBufferLocked(state, id); });
}
#ifdef STRATA_PAL792_NATIVE_HOST
// Defined in Pal792Host.inl. hipHostRegister uses the same registration path.
int CreateHostResource(ResourceState&, uint32_t, uint64_t, Pal792Buffer, bool, void*, Pal792Buffer*, uint64_t*);
bool MapTransferPages(ResourceState& state, uint32_t ordinal) {
    auto& address = state.transfer_va[ordinal];
    if (address) return true;
    if (!state.transfer_pages) {
        state.transfer_pages = VirtualAlloc(nullptr, StageBytes, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
        if (!state.transfer_pages) return false;
    }
    Pal792Buffer handle{};
    return CreateHostResource(state, ordinal, StageBytes, 0, false, state.transfer_pages, &handle, &address) == Pal792Ok;
}
#endif

int CloseResources(Pal792Session session) {
    return ReleaseWithSession(session, [](ResourceState& state) -> int { ShutdownResources(state); return Pal792Ok; });
}
} // namespace

extern "C" int strataPal792CopyDeviceBuffers(Pal792Session session, Pal792Buffer source, uint64_t source_offset,
                                             Pal792Buffer destination, uint64_t destination_offset, uint64_t bytes) {
    return WithSession(session, [&](ResourceState& state) -> int {
        const auto src = state.buffers.find(source), dst = state.buffers.find(destination);
        if (src == state.buffers.end() || dst == state.buffers.end()) return Pal792BadHandle;
        const auto& in = src->second;
        const auto& out = dst->second;
        if (source_offset > in.requested || bytes > in.requested - source_offset ||
            destination_offset > out.requested || bytes > out.requested - destination_offset) return Pal792BadArgument;
        if (!bytes) return Pal792Ok;
        const uint64_t from = in.gpu_va + source_offset, to = out.gpu_va + destination_offset;
        if (in.device_index != out.device_index) {
#ifdef STRATA_PAL792_NATIVE_HOST
            // Each GPU sees its own registered view of the same pages. Both system-scope
            // dispatches finish before this region can be reused by another chunk or caller.
            if (!MapTransferPages(state, in.device_index) || !MapTransferPages(state, out.device_index)) return Pal792BadDevice;
            for (uint64_t done = 0; done < bytes;) {
                const auto count = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
                int status = CopyOnQueue(state.devices[in.device_index], in.device_index,
                                         from + done, state.transfer_va[in.device_index], count);
                if (status != Pal792Ok) return status;
                status = CopyOnQueue(state.devices[out.device_index], out.device_index,
                                     state.transfer_va[out.device_index], to + done, count);
                if (status != Pal792Ok) return status;
                done += count;
            }
            return Pal792Ok;
#else
            return Pal792BadDevice;
#endif
        }
        if (from == to) return Pal792Ok;
        if (bytes > (from < to ? to - from : from - to)) return Pal792BadArgument;
        auto& device = state.devices[in.device_index];
        for (uint64_t done = 0; done < bytes;) {
            // The staging kernel takes a uint32 count. Its existing 4 MiB launch size also bounds each fence wait.
            const auto chunk = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
            const int status = CopyOnQueue(device, in.device_index, from + done, to + done, chunk);
            if (status != Pal792Ok) return status;
            done += chunk;
        }
        return Pal792Ok;
    });
}

extern "C" int strataPal792QueryComputeProperties(Pal792Session session, uint32_t ordinal, Pal792ComputeProperties* out) {
    if (!out) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count) return Pal792BadDevice;
        *out = state.devices[ordinal].compute;
        return Pal792Ok;
    });
}

extern "C" __declspec(dllexport) int strataPal792GetResourceInterface(uint32_t version, uint32_t bytes, Pal792ResourceApi* out) {
    if (version != 1 || bytes != sizeof(Pal792ResourceApi) || !out) return Pal792BadArgument;
    *out = {OpenResources, DescribeResource, AllocateResource, CopyResource<true>, CopyResource<false>,
            DispatchResource, ReleaseResource, CloseResources};
    return Pal792Ok;
}
