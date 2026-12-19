// WDDM PAL 792. Call only entries verified in the existing signed provider layouts.
#include "VirtualMemoryRaw.hpp"

namespace {
using RemapPages = Pal::Result (*)(void*, uint32_t, const Pal::VirtualMemoryRemapRange*, bool, Pal::IFence*);
constexpr rva::Pair QueueRemapPages{0x6abd40, 0x65b8e0};
constexpr rva::Pair QueueOsRemapPages{0x6b4080, 0x663c30};
static_assert(sizeof(Pal::VirtualMemoryRemapRange) == 0x30);
static_assert(offsetof(Pal::VirtualMemoryRemapRange, pRealGpuMem) == 0x10);
static_assert(offsetof(Pal::VirtualMemoryRemapRange, realStartOffset) == 0x18);
static_assert(offsetof(Pal::VirtualMemoryRemapRange, size) == 0x20);
static_assert(offsetof(Pal::VirtualMemoryRemapRange, virtualAccessMode) == 0x28);

RemapPages GetWddmRemap(const ResourceDevice& dev) {
    const auto module = dev.calls.module;
    const auto method = ReadObjectMethod(dev.queue.object, module, 0x68);
    const auto osMethod = ReadObjectMethod(dev.queue.object, module, 0x120);
    return QueueRemapPages.Matches(module, method) && QueueOsRemapPages.Matches(module, osMethod)
        ? reinterpret_cast<RemapPages>(method) : nullptr;
}

int CreateVaReservation(ResourceDevice& dev, uint32_t ordinal, uint64_t bytes, uint64_t alignment,
                        ResourceBuffer* owner, uint64_t requested, ResourceBuffer& buffer) {
    if (!GetWddmRemap(dev)) {
        TracePal("PAL VMM[%u]: remap entry unavailable\n", ordinal);
        return Pal792DriverUnavailable;
    }
    LegacyGpuMemoryCreateInfo info{};
    Pal::GpuMemoryCreateFlags flags{};
    flags.virtualAlloc = 1;
    if (owner) {
        flags.useReservedGpuVa = 1;
        info.address_or_owner = reinterpret_cast<uintptr_t>(owner->native.object);
    } else if (requested) {
        flags.startVaHintFlag = 1;
        info.address_or_owner = requested;
    }
    info.flags = flags.u64All;
    info.size = bytes;
    info.alignment = alignment;
    info.va_range = static_cast<uint32_t>(Pal::VaRange::Svm);
    info.heap_count = 0;
    buffer.device_index = ordinal;
    const int status = CreateOwnedObject(dev, &info, dev.calls.get_gpu_memory_size, dev.calls.create_gpu_memory,
                                         rva::DestroyGpuMemory, buffer.native);
    if (status != Pal792Ok) {
        TracePal("PAL VMM[%u]: reserve at %llx returned %d\n", ordinal, requested, status);
        return status;
    }
    std::array<uint64_t, 2> desc{};
    std::memcpy(desc.data(), static_cast<const std::byte*>(buffer.native.object) + 8, sizeof(desc));
    if (!desc[0] || desc[0] % alignment || desc[1] < bytes || desc[0] > UINTPTR_MAX - bytes ||
        (requested && desc[0] != requested)) {
        TracePal("PAL VMM[%u]: hint %llx returned va %llx\n", ordinal, requested, desc[0]);
        buffer.native.reset();
        return Pal792OperationFailed;
    }
    buffer.gpu_va = desc[0];
    buffer.requested = bytes;
    buffer.svmPeer = owner != nullptr;
    // Virtual PAL objects have neither a residency reference nor a CPU mapping.
    return Pal792Ok;
}
}

namespace Pal792Clr::Official {
uint64_t GpuVaGranularity(Pal792Session session, uint32_t ordinal) {
    uint64_t result{};
    WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count) return Pal792BadDevice;
        ResourceBuffer trial;
        auto& dev = state.devices[ordinal];
        // Probe with a real VA-only object in the PAL SVM partition. No VRAM is committed.
        const int rc = CreateVaReservation(dev, ordinal, BufferAlignment, BufferAlignment, nullptr, 0, trial);
        if (rc == Pal792Ok) { result = BufferAlignment; trial.native.reset(); }
        return rc;
    });
    return result;
}

int ReserveGpuVa(Pal792Session session, uint32_t ordinal, uint64_t bytes, uint64_t alignment,
                 Pal792Buffer firstAdapter, uint64_t requested, Pal792Buffer* out, uint64_t* address) {
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count || !out || !address || !bytes || bytes % BufferAlignment ||
            alignment < BufferAlignment || (alignment & (alignment - 1))) return Pal792BadArgument;
        ResourceBuffer* owner{};
        if (firstAdapter) {
            auto entry = state.buffers.find(firstAdapter);
            if (entry == state.buffers.end()) return Pal792BadHandle;
            owner = &entry->second;
            if (owner->resident || !owner->native.object || owner->device_index == ordinal ||
                !requested || owner->gpu_va != requested || bytes != owner->requested) return Pal792BadArgument;
        }
        if (!state.next_id) return Pal792OutOfMemory;
        const auto id = state.next_id++;
        auto entry = state.buffers.try_emplace(id).first;
        const int rc = CreateVaReservation(state.devices[ordinal], ordinal, bytes, alignment, owner, requested, entry->second);
        if (rc != Pal792Ok) { state.buffers.erase(entry); return rc; }
        TracePal("PAL VMM[%u]: reserve va=%llx size=%llu linked=%d\n", ordinal, entry->second.gpu_va,
                 bytes, static_cast<int>(entry->second.svmPeer));
        *out = id;
        *address = entry->second.gpu_va;
        return Pal792Ok;
    });
}

int RemapGpuVa(Pal792Session session, uint32_t ordinal, Pal792Buffer range, uint64_t offset,
               Pal792Buffer backing, uint64_t backingOffset, uint64_t bytes) {
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count || !bytes || (offset | backingOffset | bytes) % BufferAlignment)
            return Pal792BadArgument;
        auto& dev = state.devices[ordinal];
        const auto remap = GetWddmRemap(dev);
        const auto va = state.buffers.find(range);
        if (!remap || va == state.buffers.end()) return Pal792BadHandle;
        auto& view = va->second;
        if (view.resident || view.device_index != ordinal || offset > view.requested ||
            bytes > view.requested - offset) return Pal792BadArgument;
        Pal::IGpuMemory* real{};
        if (backing) {
            const auto it = state.buffers.find(backing);
            if (it == state.buffers.end()) return Pal792BadHandle;
            const auto& mem = it->second;
            if (!mem.resident || mem.device_index != ordinal || backingOffset > mem.requested ||
                bytes > mem.requested - backingOffset) return Pal792BadArgument;
            real = static_cast<Pal::IGpuMemory*>(mem.native.object);
        }
        if (!dev.submission.dispatch) {
            const int rc = InitializeCommands(dev, ordinal);
            if (rc) { ReleaseCommands(dev); return rc; }
        }
        auto* fence = static_cast<Pal::IFence*>(dev.fence.object);
        if (dev.submission.reset_queue_fence(dev.device, 1, &fence) != Pal::Result::Success) return Pal792OperationFailed;
        Pal::VirtualMemoryRemapRange pageRange{static_cast<Pal::IGpuMemory*>(view.native.object), offset,
                                                real, backingOffset, bytes, Pal::VirtualGpuMemAccessMode::NoAccess};
        const auto result = remap(dev.queue.object, 1, &pageRange, false, fence);
        if (result != Pal::Result::Success) {
            TracePal("PAL VMM[%u]: RemapVirtualMemoryPages returned %d\n", ordinal, int(result));
            return Pal792OperationFailed;
        }
        if (WaitForModelFence(dev.submission, *dev.device, fence, 5'000'000'000ULL, ordinal) != Pal::Result::Success)
            throw SubmissionUnconfirmed{};
        return Pal792Ok;
    });
}
}
