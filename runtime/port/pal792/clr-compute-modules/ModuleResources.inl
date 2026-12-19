// Program and buffer handles stay valid under the resource registry lock through fence completion.
#include "PrivateScratch.h"
#include "SingleGridRecord.h"
#include "../../src/shared/amdgpu-windows-interop/sc/HSAIL/include/amd_hsa_queue.h"
namespace {
struct ResidentProgram {
    qwen_module::Image image;
    Pal792Buffer code{};
    uint32_t device_index{};
};
struct ResolvedFunction { Pal792Program program; qwen_module::Kernel kernel; };
struct ProgramState {
    // The raw provider owns one fenced compute queue per adapter. Each queue uses its own GPU VA.
    std::array<ResourceBuffer, Pal::MaxDevices> hsa_queues{};
    std::array<uint64_t, Pal::MaxDevices> next_dispatch_ids{};  // One sequence per device queue.
    std::map<Pal792Program, ResidentProgram> programs;
    std::map<Pal792Function, ResolvedFunction> functions;
};
ProgramState& Programs() { static ProgramState state; return state; }
void ClearPrograms(ResourceState& state) {
    auto& registry=Programs();
    registry.functions.clear();
    for (auto& item : registry.programs) ReleaseBufferLocked(state, item.second.code);
    registry.programs.clear();
    registry.next_dispatch_ids.fill(0);
    for (uint32_t i = 0; i < state.count; ++i) DropBuffer(state.devices[i], registry.hsa_queues[i]);
}

int WriteMapped(ResourceBuffer& buffer, const void* data, size_t bytes) {
    if (!bytes || bytes>buffer.requested) return Pal792BadArgument;
    void* ptr=nullptr;
    if (buffer.mapping.map(buffer.native.object,&ptr)!=Pal::Result::Success) return Pal792OperationFailed;
    const bool valid=IsWritableRange(ptr,bytes);
    if (valid) { std::memcpy(ptr,data,bytes); MemoryBarrier(); }
    if (buffer.mapping.unmap(buffer.native.object)!=Pal::Result::Success) throw SubmissionUnconfirmed{};
    return valid ? Pal792Ok : Pal792OperationFailed;
}
int LoadProgram(Pal792Session s, uint32_t ordinal, const void* raw, uint64_t bytes, Pal792Program* out) {
    if (!out || !raw || !bytes) return Pal792BadArgument;
    *out=0;
    return WithSession(s,[&](ResourceState& state)->int {
        if (ordinal>=state.count) return Pal792BadDevice;
        if (!state.next_id) return Pal792OutOfMemory;
        auto& programs=Programs().programs;
        const auto id=state.next_id++;
        const auto it=programs.try_emplace(id).first;
        auto& program=it->second;
        program.device_index=ordinal;
        int status;
        // LoadHsaImage can allocate, but has acquired no PAL resource until it succeeds.
        auto& dev=state.devices[ordinal];
        // The program is allocated in the adapter's CPU-visible local heap below.
        const auto capacity=dev.info.cpu_visible_local_bytes & ~(BufferAlignment-1);
        try { status=qwen_module::LoadHsaImage(raw,bytes,program.image,capacity); }
        catch (...) { programs.erase(it); throw; }
        if (status != Pal792Ok || !state.next_id) {
            programs.erase(it);
            return status == Pal792Ok ? Pal792OutOfMemory : status;
        }
        program.code = state.next_id++;
        ResourceBuffer* code;
        try { code = &state.buffers.try_emplace(program.code).first->second; }
        catch (...) { programs.erase(it); throw; }
        status = CreateBuffer(dev, ordinal, program.image.loaded.size(), *code);
        if (status == Pal792Ok && !qwen_module::ApplyRelocations(program.image, code->gpu_va))
            status = Pal792UnsupportedProgram;
        if (status == Pal792Ok) status = WriteMapped(*code, program.image.loaded.data(), program.image.loaded.size());
        if (status != Pal792Ok) { ReleaseBufferLocked(state, program.code); programs.erase(it); return status; }
        *out=id; return Pal792Ok;
    });
}
int FindFunction(Pal792Session s, Pal792Program id, const char* name, Pal792Function* out) {
    if (!name || !out) return Pal792BadArgument;
    *out=0;
    return WithSession(s,[&](ResourceState& state)->int {
        auto& registry=Programs(); const auto p=registry.programs.find(id);
        if (p==registry.programs.end()) return Pal792BadHandle;
        if (!state.next_id) return Pal792OutOfMemory;
        qwen_module::Kernel kernel;
        const int rc=qwen_module::Resolve(p->second.image,name,kernel);
        if (rc) {
            const auto why = p->second.image.unsupported.find(name);
            if (why != p->second.image.unsupported.end())
                TracePal("device[%u] unsupported kernel %s: %s\n", p->second.device_index, name, why->second.c_str());
            return rc;
        }
        const auto fn=state.next_id++;
        registry.functions.emplace(fn,ResolvedFunction{id,std::move(kernel)});
        *out=fn; return Pal792Ok;
    });
}
template<class T> T KernelScalar(const Pal792KernelArg& arg) {
    T value{}; std::memcpy(&value,arg.value,sizeof(value)); return value;
}
bool QwenArgumentExtents(const qwen_module::Kernel& kernel, const Pal792KernelArg* a,
                         uint32_t grid, uint16_t block) {
    const bool embedding=(kernel.operation==qwen_module::Operation::Embedding);
    const size_t count_slot=embedding ? 3 : kernel.operation==qwen_module::Operation::Scale ? 1 : 2;
    if (a[count_slot].value_bytes!=sizeof(int64_t)) return false;
    const auto signed_count=KernelScalar<int64_t>(a[count_slot]);
    if (signed_count<=0 || signed_count>UINT32_MAX) return false;
    const auto n=static_cast<uint64_t>(signed_count);
    if (block!=256 || grid!=(n+block-1)/block*block) return false;
    if (!embedding) {
        return a[0].span>=n*sizeof(float) && (kernel.operation!=qwen_module::Operation::Add || a[1].span>=n*sizeof(float));
    }
    if (a[4].value_bytes!=4 || a[5].value_bytes!=4 || a[6].value_bytes!=4) return false;
    const auto bits=KernelScalar<int32_t>(a[4]), bias=KernelScalar<int32_t>(a[5]), group=KernelScalar<int32_t>(a[6]);
    if ((bits!=1 && bits!=2 && bits!=4 && bits!=8) || group<=0 || bias>INT32_MAX-((1<<bits)-1)) return false;
    const auto groups=(n+static_cast<uint32_t>(group)-1)/static_cast<uint32_t>(group);
    return a[0].span>=(n*bits+7)/8 && a[1].span>=groups*sizeof(float) &&
           (!a[2].buffer || a[2].span>=groups*sizeof(float)) && a[7].span>=n*sizeof(float);
}
bool ValidGeometry(const Pal792LaunchGeometry& size, const qwen_module::Kernel& kernel) {
    if (size.dimensions < 1 || size.dimensions > 3 || kernel.group_bytes > 65536 ||
        size.dynamic_lds_bytes > 65536 - kernel.group_bytes) return false;
    uint64_t group_items = 1;
    for (unsigned axis = 0; axis < 3; ++axis) {
        if (!size.grid[axis] || !size.block[axis] || size.grid[axis] % size.block[axis] ||
            (axis >= size.dimensions && (size.grid[axis] != 1 || size.block[axis] != 1))) return false;
        group_items *= size.block[axis];
    }
    return group_items <= kernel.max_group && group_items <= 1024;
}
// The per-device submission lock or the exclusive registry lock protects this mapping.
// The preceding submission completes its fence before the slot is reused.
int MapModuleArguments(ResourceDevice& dev, uint32_t ordinal) {
    if (dev.mapped_module_args) return Pal792Ok;
    auto& buffer = dev.module_args;
    if (!buffer.resident) {
        const int status = CreateBuffer(dev, ordinal, ProbeAllocationBytes, buffer);
        if (status != Pal792Ok) return status;
    }
    void* address = nullptr;
    if (buffer.mapping.map(buffer.native.object, &address) != Pal::Result::Success) return Pal792OperationFailed;
    if (!IsWritableRange(address, buffer.requested)) {
        if (buffer.mapping.unmap(buffer.native.object) != Pal::Result::Success) throw SubmissionUnconfirmed{};
        return Pal792OperationFailed;
    }
    dev.mapped_module_args = address;
    return Pal792Ok;
}

bool ParallelModuleSubmissions() noexcept {
    static const bool enabled = [] {
        char value[2]{};
        // A collective can wait on a peer GPU while its own submission fence is outstanding.
        const auto length = GetEnvironmentVariableA("STRATA_PAL792_PARALLEL_DEVICES", value, sizeof(value));
        return length == 0 || (length == 1 && value[0] == '1');
    }();
    return enabled;
}

template<class Submit>
int WithModuleSubmission(ResourceState& state, uint32_t ordinal, bool parallel, Submit&& submit) {
    auto& dev = state.devices[ordinal];
    if (!parallel) return submit(dev);  // Caller already owns the registry exclusively.
    std::lock_guard guard(state.module_submission_locks[ordinal]);
    if (state.quarantined.load()) return Pal792CompletionUnknown;
    try {
        const int status = submit(dev);
        if (status == Pal792CompletionUnknown) state.quarantined.store(true);
        return status;
    } catch (...) {
        // Publish uncertainty before another submission can acquire this adapter's queue.
        // The registry's exclusive operations also check this flag before releasing resources.
        state.quarantined.store(true);
        return Pal792CompletionUnknown;
    }
}

int BindHsaQueue(ResourceDevice& dev, uint32_t ordinal, uint64_t& address) {
    auto& queue = Programs().hsa_queues[ordinal];
    if (!queue.resident) {
        // ROCclr PAL VirtualGPU::allocHsaQueueMem also gives kernels a GPU-local
        // amd_queue_t with the OS-assigned local/private apertures in its header.
        constexpr size_t private_offset = offsetof(Pal::DeviceProperties, gpuMemoryProperties.privateApertureBase);
        constexpr size_t shared_offset = offsetof(Pal::DeviceProperties, gpuMemoryProperties.sharedApertureBase);
        static_assert(private_offset == 0x778 && shared_offset == 0x780);
        static_assert(sizeof(amd_queue_t) == 256 && offsetof(amd_queue_t, group_segment_aperture_base_hi) == 64 &&
                      offsetof(amd_queue_t, private_segment_aperture_base_hi) == 68);
        LegacyDeviceProperties props{};
        if (dev.calls.get_properties(dev.device, props.bytes.data()) != Pal::Result::Success)
            return Pal792OperationFailed;
        const uint64_t local = props.Read<uint64_t>(shared_offset);
        const uint64_t priv = props.Read<uint64_t>(private_offset);
        if (!local || !priv || local == priv || (local & UINT32_MAX) || (priv & UINT32_MAX))
            return Pal792UnsupportedKernel;
        amd_queue_t image{};
        image.group_segment_aperture_base_hi = static_cast<uint32_t>(local >> 32);
        image.private_segment_aperture_base_hi = static_cast<uint32_t>(priv >> 32);
        int status = CreateBuffer(dev, ordinal, sizeof(image), queue);
        if (status != Pal792Ok) return status;
        status = WriteMapped(queue, &image, sizeof(image));
        if (status != Pal792Ok) { DropBuffer(dev, queue); return status; }
        TracePal("device[%u] HSA queue 0x%llx, group/private apertures 0x%x/0x%x\n", ordinal,
                 queue.gpu_va, image.group_segment_aperture_base_hi, image.private_segment_aperture_base_hi);
    }
    address = queue.gpu_va;
    return Pal792Ok;
}

struct PackedModuleLaunch {
    alignas(64) std::array<uint8_t, 64> descriptor;
    const qwen_module::Kernel* kernel{};
    std::vector<uint8_t> arguments;
};

int PrepareModuleLaunch(const ResourceState& state, const Pal792ModuleBatchItem& item,
                        PackedModuleLaunch& storage, PreparedModuleDispatch& dispatch, uint32_t& ordinal,
                        uint64_t device_stack_bytes, uint64_t heap_address, uint64_t hostcall_address) {
    const auto& registry = Programs();
    const auto function = registry.functions.find(item.function);
    if (function == registry.functions.end()) return Pal792BadHandle;
    const auto& program = registry.programs.at(function->second.program);
    const auto& kernel = function->second.kernel;
    storage.kernel = &kernel;
    const auto& size = item.geometry;
    if (item.count != kernel.args.size() || (item.count && !item.args) || !ValidGeometry(size, kernel))
        return Pal792BadArgument;
    const bool generic = kernel.operation == qwen_module::Operation::Generic;
    const uint64_t argument_bytes = kernel.dispatch_id_offset == UINT32_MAX ? kernel.arg_bytes :
                                    uint64_t{kernel.dispatch_id_offset} + 2 * sizeof(uint64_t);
    const auto padded = (argument_bytes + 63u) & ~uint64_t{63};
    if (padded + sizeof(KernelDispatchPacket) > ProbeAllocationBytes) return Pal792UnsupportedKernel;
    auto& arguments = storage.arguments;
    arguments.resize(padded + sizeof(KernelDispatchPacket));
    for (uint32_t i = 0; i < item.count; ++i) {
        const auto& layout = kernel.args[i];
        const auto& arg = item.args[i];
        if (layout.buffer) {
            if (arg.value || arg.value_bytes) return Pal792BadArgument;
            uint64_t address = 0;
            if (arg.buffer) {
                const auto it = state.buffers.find(arg.buffer);
                if (it == state.buffers.end()) return Pal792BadHandle;
                const auto& buffer = it->second;
                if (buffer.device_index != program.device_index) return Pal792BadDevice;
                if (!arg.span || arg.offset > buffer.requested || arg.span > buffer.requested - arg.offset ||
                    arg.offset > UINT64_MAX - buffer.gpu_va) return Pal792BadArgument;
                address = buffer.gpu_va + arg.offset;
                const bool packed = kernel.operation == qwen_module::Operation::Embedding && i == 0;
                if (!generic && !packed && address % alignof(float)) return Pal792BadArgument;
            } else if (arg.offset || arg.span) return Pal792BadArgument;
            std::memcpy(arguments.data() + layout.offset, &address, sizeof(address));
        } else {
            if (arg.buffer || arg.offset || arg.span || !arg.value || arg.value_bytes != layout.size)
                return Pal792BadArgument;
            std::memcpy(arguments.data() + layout.offset, arg.value, layout.size);
        }
    }
    if (!qwen_module::WriteHiddenArguments(kernel, size, arguments.data(), static_cast<uint32_t>(padded)))
        return Pal792BadArgument;
    if (kernel.heap_arg_offset != UINT32_MAX) {
        if (!heap_address) return Pal792UnsupportedKernel;
        std::memcpy(arguments.data() + kernel.heap_arg_offset, &heap_address, sizeof(heap_address));
    }
    if (kernel.hostcall_arg_offset != UINT32_MAX) {
        if (!hostcall_address) return Pal792UnsupportedKernel;
        std::memcpy(arguments.data() + kernel.hostcall_arg_offset, &hostcall_address, sizeof(hostcall_address));
    }
    if (!generic && (size.grid[1] != 1 || size.grid[2] != 1 ||
        !QwenArgumentExtents(kernel, item.args, size.grid[0], size.block[0]))) return Pal792BadArgument;

    auto& packet = dispatch.packet;
    packet.setup = static_cast<uint16_t>(size.dimensions);
    packet.workgroup_size_x = size.block[0];
    packet.workgroup_size_y = size.block[1];
    packet.workgroup_size_z = size.block[2];
    packet.grid_size_x = size.grid[0];
    packet.grid_size_y = size.grid[1];
    packet.grid_size_z = size.grid[2];
    packet.group_segment_size = kernel.group_bytes + size.dynamic_lds_bytes;
    packet.private_segment_size = kernel.private_bytes;
    if (kernel.dynamic_stack) {
        // A legacy caller supplies no device setting. A batch must be retried as individual launches.
        if (!device_stack_bytes || device_stack_bytes > pal792_scratch::max_lane_bytes)
            return Pal792UnsupportedKernel;
        const auto fixed = (kernel.private_bytes + 15u) & ~15u;
        packet.private_segment_size = (std::max)(fixed, static_cast<uint32_t>(device_stack_bytes));
    }
    dispatch.scratch_vgprs = kernel.scratch_vgprs;
    packet.kernel_object = state.buffers.at(program.code).gpu_va + kernel.descriptor_va;
    if (kernel.dispatch_id_offset != UINT32_MAX) {
        const auto original_entry = state.buffers.at(program.code).gpu_va + kernel.original_entry_va;
        std::memcpy(arguments.data() + kernel.dispatch_id_offset + 8, &original_entry, sizeof(original_entry));
    }
    storage.descriptor = kernel.descriptor;
    dispatch.descriptor = storage.descriptor.data();
    dispatch.padded_arg_bytes = static_cast<uint32_t>(padded);
    ordinal = program.device_index;
    return Pal792Ok;
}

// Called under the device submission lock (or exclusive registry lock), after its previous
// fence completed. Growing the ring never retires the working allocation on a new allocation failure.
int BindPrivateScratch(ResourceDevice& dev, uint32_t ordinal, PreparedModuleDispatch* items, uint32_t count) {
    uint32_t required = 0;
    for (uint32_t i = 0; i < count; ++i) {
        uint32_t bytes{};
        if (!pal792_scratch::RingBytes(items[i].packet.private_segment_size, items[i].scratch_vgprs,
                                      dev.compute.available_cus, bytes)) return Pal792UnsupportedKernel;
        required = (std::max)(required, bytes);
    }
    if (!required) return Pal792Ok;
    auto& ring = dev.private_scratch;
    if (required > ring.requested) {
        ResourceBuffer next{};
        int result = CreateBuffer(dev, ordinal, required, next, Pal::GpuHeapInvisible, BufferUsage::PrivateScratch);
        if (result == Pal792OutOfMemory || result == Pal792OperationFailed)
            result = CreateBuffer(dev, ordinal, required, next, Pal::GpuHeapLocal, BufferUsage::PrivateScratch);
        if (result != Pal792Ok) return result;
        std::swap(next, ring);
        DropBuffer(dev, next);
        TracePal("device[%u] private scratch ring %u bytes in GPU-local memory\n", ordinal, required);
    }
    for (uint32_t i = 0; i < count; ++i) {
        if (items[i].packet.private_segment_size) {
            items[i].scratch_va = ring.gpu_va;
            items[i].scratch_bytes = static_cast<uint32_t>(ring.requested);
        }
    }
    return Pal792Ok;
}

template<size_t Capacity>
int LaunchModuleItems(Pal792Session session, const Pal792ModuleBatchItem* items, uint32_t count,
                      uint64_t device_stack_bytes = 0, uint64_t heap_address = 0, uint64_t hostcall_address = 0,
                      bool single_grid_record = false) {
    if (single_grid_record && (Capacity != 1 || count != 1)) return Pal792BadArgument;
    const bool parallel = ParallelModuleSubmissions();
    if (parallel && RtlDllShutdownInProgress()) return Pal792CompletionUnknown;
    auto launch = [&](ResourceState& state) -> int {
        std::array<PackedModuleLaunch, Capacity> storage;
        std::array<PreparedModuleDispatch, Capacity> dispatches{};
        size_t total_bytes = 0;
        uint32_t ordinal = 0;
        std::shared_lock registry(state.hostcallRegistry);
        for (uint32_t n = 0; n < count; ++n) {
            uint32_t item_ordinal = 0;
            const int status = PrepareModuleLaunch(state, items[n], storage[n], dispatches[n], item_ordinal,
                                                   device_stack_bytes, heap_address, hostcall_address);
            if (status != Pal792Ok) return count > 1 && status == Pal792UnsupportedKernel ? Pal792BatchUnavailable : status;
            if (single_grid_record) {
                if (storage[n].kernel->grid_sync_arg_offset == UINT32_MAX) return Pal792UnsupportedKernel;
                if (storage[n].arguments.size() > ProbeAllocationBytes - pal792_grid::RecordBytes) return Pal792BadArgument;
                storage[n].arguments.resize(storage[n].arguments.size() + pal792_grid::RecordBytes);
            }
            if (n && item_ordinal != ordinal) return Pal792BadDevice;
            ordinal = item_ordinal;
            total_bytes += storage[n].arguments.size();
        }
        // Every individual record fits. Only the combined storage can exceed the arena here.
        if (total_bytes > ProbeAllocationBytes) return Pal792BatchUnavailable;
        registry.unlock();
        HostcallLaunchScope services(state, hostcall_address != 0);
        return WithModuleSubmission(state, ordinal, parallel, [&](ResourceDevice& dev) -> int {
            if (count > 1) {
                if (!dev.submission.dispatch) {
                    const int status = InitializeCommands(dev, ordinal);
                    if (status != Pal792Ok) { ReleaseCommands(dev); return status; }
                }
                if (!dev.submission.kernel_barrier) return Pal792BatchUnavailable;
            }
            const int status = MapModuleArguments(dev, ordinal);
            if (status != Pal792Ok) return status;
            const int scratch_status = BindPrivateScratch(dev, ordinal, dispatches.data(), count);
            if (scratch_status != Pal792Ok) return scratch_status;
            const auto& buffer = dev.module_args;
            if (total_bytes > buffer.requested || total_bytes > UINT64_MAX - buffer.gpu_va)
                return Pal792OperationFailed;
            auto* mapped = static_cast<uint8_t*>(dev.mapped_module_args);
            size_t offset = 0;
            for (uint32_t n = 0; n < count; ++n) {
                auto& dispatch = dispatches[n];
                auto& bytes = storage[n].arguments;
                const auto& kernel = *storage[n].kernel;
                if (single_grid_record &&
                    !pal792_grid::Bind(items[n].geometry, kernel.grid_sync_arg_offset, kernel.arg_bytes,
                                       buffer.gpu_va + offset, bytes.size() - pal792_grid::RecordBytes,
                                       bytes.data(), bytes.size())) return Pal792BadArgument;
                if (kernel.queue_sgpr || kernel.queue_arg_offset != UINT32_MAX) {
                    const int rc = BindHsaQueue(dev, ordinal, dispatch.queue_va);
                    if (rc != Pal792Ok) return rc;
                    if (kernel.queue_arg_offset != UINT32_MAX)
                        std::memcpy(bytes.data() + kernel.queue_arg_offset, &dispatch.queue_va, sizeof(dispatch.queue_va));
                }
                if (kernel.dispatch_id_offset != UINT32_MAX) {
                    const uint64_t packet_id = Programs().next_dispatch_ids[ordinal] + n;
                    std::memcpy(bytes.data() + kernel.dispatch_id_offset, &packet_id, sizeof(packet_id));
                }
                dispatch.packet.kernarg_address = buffer.gpu_va + offset;
                std::memcpy(bytes.data() + dispatch.padded_arg_bytes, &dispatch.packet, sizeof(dispatch.packet));
                std::memcpy(mapped + offset, bytes.data(), bytes.size());
                offset += bytes.size();
            }
            MemoryBarrier();
            const KernelMemory submission{buffer.native.object, buffer.mapping, buffer.gpu_va, nullptr,
                                          nullptr, dispatches.data(), count};
            const auto result = SubmitResource(dev, ordinal, submission);
            if (result == Pal792Ok) Programs().next_dispatch_ids[ordinal] += count;
            return result;
        });
    };
    if (parallel) return WithSession<std::shared_lock<std::shared_mutex>>(session, launch);
    return WithSession(session, launch);
}

int LaunchFunctionND(Pal792Session session, Pal792Function id, const Pal792LaunchGeometry* size,
                     const Pal792KernelArg* args, uint32_t argc) {
    if (!size || (argc && !args)) return Pal792BadArgument;
    const Pal792ModuleBatchItem item{id, *size, args, argc};
    return LaunchModuleItems<1>(session, &item, 1);
}

int LaunchFunctionBatch(Pal792Session session, const Pal792ModuleBatchItem* items, uint32_t count) {
    if (!items || count < 2 || count > Pal792MaxBatchItems) return Pal792BadArgument;
    return LaunchModuleItems<Pal792MaxBatchItems>(session, items, count);
}
int LaunchFunction(Pal792Session s, Pal792Function id, uint32_t grid, uint16_t block,
                   const Pal792KernelArg* args, uint32_t count) {
    const Pal792LaunchGeometry size{1, {grid, 1, 1}, {block, 1, 1}, 0};
    return LaunchFunctionND(s, id, &size, args, count);
}
int UnloadProgram(Pal792Session s, Pal792Program id) {
    return ReleaseWithSession(s,[&](ResourceState& state)->int {
        auto& registry=Programs(); const auto it=registry.programs.find(id);
        if (it==registry.programs.end()) return Pal792BadHandle;
        for (auto fn=registry.functions.begin(); fn!=registry.functions.end();) {
            if (fn->second.program==id) fn=registry.functions.erase(fn); else ++fn;
        }
        ReleaseBufferLocked(state, it->second.code);
        registry.programs.erase(it); return Pal792Ok;
    });
}
} // namespace
// Internal ROCclr entry. The public module interfaces keep their original ABI.
extern "C" int strataPal792LaunchSingleGridRecord(Pal792Session session, const Pal792ModuleBatchItem* item,
                                                  uint64_t stack_bytes) {
    if (!item) return Pal792BadArgument;
    return LaunchModuleItems<1>(session, item, 1, stack_bytes, 0, 0, true);
}
extern "C" int strataPal792LaunchWithHeap(Pal792Session session, const Pal792ModuleBatchItem& item,
                                          uint64_t stack_bytes, uint64_t heap_address) {
    return LaunchModuleItems<1>(session, &item, 1, stack_bytes, heap_address);
}
extern "C" int strataPal792LaunchWithServices(Pal792Session session, const Pal792ModuleBatchItem& item,
                                              uint64_t stack_bytes, uint64_t heap_address, uint64_t hostcall_address) {
    return LaunchModuleItems<1>(session, &item, 1, stack_bytes, heap_address, hostcall_address);
}
extern "C" int strataPal792LaunchWithStack(Pal792Session session, Pal792Function function,
                                           const Pal792LaunchGeometry* geometry, const Pal792KernelArg* args,
                                           uint32_t count, uint64_t device_stack_bytes) {
    if (!geometry || (count && !args)) return Pal792BadArgument;
    const Pal792ModuleBatchItem item{function, *geometry, args, count};
    return LaunchModuleItems<1>(session, &item, 1, device_stack_bytes);
}
extern "C" int strataPal792RetainGlobal(Pal792Session s, Pal792Program id, const char* name, Pal792GlobalView* out) {
    if (!name || !out) return Pal792BadArgument;
    *out = {};
    return WithSession(s, [&](ResourceState& state) -> int {
        const auto& programs = Programs().programs;
        const auto prog = programs.find(id);
        if (prog == programs.end()) return Pal792BadHandle;
        const auto& globals = prog->second.image.globals;
        const auto symbol = globals.find(name);
        if (symbol == globals.end()) return Pal792BadArgument;
        auto& buffer = state.buffers.at(prog->second.code);
        const auto& data = symbol->second;
        if (data.address > buffer.requested || !data.size || data.size > buffer.requested - data.address ||
            buffer.references == UINT32_MAX) return Pal792BadArgument;
        ++buffer.references;
        *out = {prog->second.code, buffer.gpu_va + data.address, data.address, data.size};
        return Pal792Ok;
    });
}
extern "C" __declspec(dllexport) int strataPal792GetModuleInterface(uint32_t version,uint32_t bytes,Pal792ModuleApi* out) {
    if (!out) return Pal792BadArgument;
    const Pal792ModuleApi v1{LoadProgram, FindFunction, LaunchFunction, UnloadProgram};
    if (version == 1 && bytes == sizeof(v1)) {
        *out = v1;
        return Pal792Ok;
    }
    if (version == 2 && bytes == sizeof(Pal792ModuleApiV2)) {
        *reinterpret_cast<Pal792ModuleApiV2*>(out) = {v1, LaunchFunctionND};
        return Pal792Ok;
    }
    if (version == 3 && bytes == sizeof(Pal792ModuleApiV3)) {
        *reinterpret_cast<Pal792ModuleApiV3*>(out) = {{v1, LaunchFunctionND}, LaunchFunctionBatch};
        return Pal792Ok;
    }
    return Pal792BadArgument;
}
