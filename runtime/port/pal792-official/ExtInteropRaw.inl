#include "ExtInterop.hpp"
#include "palQueueSemaphore.h"

namespace {
// PAL 792 IDevice slots 55 and 56 lie between OpenSharedGpuMemory and GetPeerGpuMemorySize.
// Both verified provider layouts put the public size/open pair at these slots.
constexpr rva::Pair ExternalMemorySizeRva{0x4f3e60, 0x4a54a0};
constexpr rva::Pair ExternalMemoryOpenRva{0x503d90, 0x4b51e0};
using ExternalMemorySize = size_t (*)(Pal::IDevice*, Pal::Result*);
using ExternalMemoryOpen = Pal::Result (*)(Pal::IDevice*, const Pal::ExternalGpuMemoryOpenInfo&,
                                           void*, void*, Pal::IGpuMemory**);
static_assert(offsetof(Pal::ExternalResourceOpenInfo, hExternalResource) == 0);
static_assert(offsetof(Pal::ExternalResourceOpenInfo, flags) == 8);

int OpenExternalBuffer(ResourceDevice& dev, uint32_t ordinal, void* handle, bool ntHandle,
                       uint64_t requested, ResourceBuffer& buffer) {
    const auto mod = dev.calls.module;
    const auto sizeEntry = ReadObjectMethod(dev.device, mod, 55 * sizeof(void*));
    const auto openEntry = ReadObjectMethod(dev.device, mod, 56 * sizeof(void*));
    if (!ExternalMemorySizeRva.Matches(mod, sizeEntry) || !ExternalMemoryOpenRva.Matches(mod, openEntry))
        return Pal792DriverUnavailable;
    Pal::Result status = Pal::Result::ErrorUnknown;
    const auto bytes = reinterpret_cast<ExternalMemorySize>(sizeEntry)(dev.device, &status);
    if (status != Pal::Result::Success || bytes < sizeof(void*) || bytes > 4 * 1024 * 1024)
        return Pal792OperationFailed;

    auto& native = buffer.native;
    native.storage = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    if (!native.storage) return Pal792OutOfMemory;
    Pal::ExternalGpuMemoryOpenInfo external{};
    external.resourceInfo.hExternalResource = handle;
    external.resourceInfo.flags.ntHandle = ntHandle;
    // PAL fills its create-info output. ROCclr requests the SVM VA partition for HIP.
    alignas(LegacyGpuMemoryCreateInfo) std::array<std::byte, sizeof(LegacyGpuMemoryCreateInfo)> createInfo{};
    const auto vaRange = static_cast<uint32_t>(Pal::VaRange::Svm);
    std::memcpy(createInfo.data() + offsetof(LegacyGpuMemoryCreateInfo, va_range), &vaRange, sizeof(vaRange));
    Pal::IGpuMemory* imported{};
    status = reinterpret_cast<ExternalMemoryOpen>(openEntry)(dev.device, external, native.storage,
                                                            createInfo.data(), &imported);
    if (status != Pal::Result::Success || !imported) {
        TracePal("PAL external buffer[%u]: open returned %d\n", ordinal, int(status));
        if (imported) throw SubmissionUnconfirmed{};
        native.reset();
        return Pal792OperationFailed;
    }
    native.object = imported;
    const auto object = reinterpret_cast<uintptr_t>(imported);
    const auto start = reinterpret_cast<uintptr_t>(native.storage);
    if (object < start || object - start > bytes - sizeof(void*)) throw SubmissionUnconfirmed{};
    const auto destroy = ReadObjectMethod(imported, mod, 0);
    if (!rva::DestroyGpuMemory.Matches(mod, destroy)) throw SubmissionUnconfirmed{};
    native.destroy = reinterpret_cast<DestroyCall>(destroy);
    std::array<uint64_t, 2> desc{};
    std::memcpy(desc.data(), static_cast<const std::byte*>(native.object) + sizeof(void*), sizeof(desc));
    if (!desc[0] || desc[1] < requested || UINT64_MAX - desc[0] < requested) {
        native.reset();
        return Pal792BadArgument;
    }
    Pal::GpuMemoryRef ref{};
    ref.pGpuMemory = imported;
    if (dev.add(dev.device, 1, &ref, static_cast<Pal::IQueue*>(dev.queue.object),
                Pal::GpuMemoryRefCantTrim) != Pal::Result::Success) {
        native.reset();
        return Pal792OperationFailed;
    }
    // Imported D3D DEFAULT-heap allocations may not be CPU-mappable. Existing un-mapped
    // resource copies use the device queue and its pinned transfer pages.
    buffer.device_index = ordinal;
    buffer.gpu_va = desc[0];
    buffer.requested = requested;
    buffer.resident = true;
    return Pal792Ok;
}
}

namespace Pal792Clr::Official {
int ImportExternalBuffer(Pal792Session session, uint32_t ordinal, void* handle, bool ntHandle,
                         uint64_t bytes, Pal792Buffer* out, uint64_t* address) {
    if (!handle || !bytes || !out || !address) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) -> int {
        if (ordinal >= state.count) return Pal792BadDevice;
        if (!state.next_id) return Pal792OutOfMemory;
        const auto id = state.next_id++;
        auto entry = state.buffers.try_emplace(id).first;
        const int status = OpenExternalBuffer(state.devices[ordinal], ordinal, handle, ntHandle, bytes, entry->second);
        if (status != Pal792Ok) {
            state.buffers.erase(entry);
            return status;
        }
        *out = id;
        *address = entry->second.gpu_va;
        return Pal792Ok;
    });
}

struct ExternalSemaphore {
    Pal792Session session{};
    uint32_t ordinal{};
    uintptr_t module{};
    OwnedPalObject native;

    ~ExternalSemaphore() {
        if (!RtlDllShutdownInProgress()) native.reset();
    }
};

std::shared_ptr<ExternalSemaphore> OpenExternalSemaphore(Pal792Session session, uint32_t ordinal,
                                                         void* handle, bool ntHandle, bool timeline) {
    // PAL 792 checks openInfo.externalSemaphore in its size query and accepts the same
    // openInfo in its placement constructor. WDDM adds two Windows calls before GetFenceSize.
    constexpr rva::Pair semaphoreSize{0x4f3e80, 0x4a54c0}, semaphoreOpen{0x4f7db0, 0x4a9140};
    static_assert(sizeof(Pal::ExternalQueueSemaphoreOpenInfo) == 16);
    static_assert(offsetof(Pal::ExternalQueueSemaphoreOpenInfo, externalSemaphore) == 8);
    std::shared_ptr<ExternalSemaphore> output;
    const int rc = WithSession(session, [&](ResourceState& state) -> int {
        if (!handle || ordinal >= state.count) return Pal792BadArgument;
        auto& dev = state.devices[ordinal];
        const auto mod = dev.calls.module;
        const auto sizeEntry = ReadObjectMethod(dev.device, mod, 97 * sizeof(void*));
        const auto openEntry = ReadObjectMethod(dev.device, mod, 98 * sizeof(void*));
        if (!semaphoreSize.Matches(mod, sizeEntry) || !semaphoreOpen.Matches(mod, openEntry)) return Pal792DriverUnavailable;
        Pal::ExternalQueueSemaphoreOpenInfo info{};
        info.externalSemaphore = handle;
        info.flags.sharedViaNtHandle = ntHandle;
        info.flags.isReference = 1;
        info.flags.timeline = timeline;
        Pal::Result status = Pal::Result::ErrorUnknown;
        const auto bytes = reinterpret_cast<DeviceCalls::SizeCall>(sizeEntry)(dev.device, &info, &status);
        if (status != Pal::Result::Success || bytes < sizeof(void*) || bytes > 4 * 1024 * 1024)
            return Pal792OperationFailed;
        auto sem = std::make_shared<ExternalSemaphore>();
        sem->session = session;
        sem->ordinal = ordinal;
        sem->module = mod;
        auto& native = sem->native;
        native.storage = VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
        if (!native.storage) return Pal792OutOfMemory;
        void* object{};
        status = reinterpret_cast<DeviceCalls::CreateCall>(openEntry)(dev.device, &info, native.storage, &object);
        if (status != Pal::Result::Success || !object) {
            if (object) { native.storage = nullptr; throw SubmissionUnconfirmed{}; }
            return Pal792OperationFailed;
        }
        // Public PAL guarantees the returned semaphore equals its caller-provided placement.
        const auto destroy = object == native.storage ? ReadObjectMethod(object, mod, 0) : 0;
        if (!destroy) { native.storage = nullptr; throw SubmissionUnconfirmed{}; }
        native.destroy = reinterpret_cast<DestroyCall>(destroy);
        native.object = object;
        output = std::move(sem);
        return Pal792Ok;
    });
    return rc == Pal792Ok ? output : nullptr;
}

int RunExternalFence(const std::shared_ptr<ExternalSemaphore>& sem, uint64_t value, bool signal) {
    constexpr rva::Pair queueSignal{0x572430, 0x523530}, queueWait{0x573550, 0x524650};
    using FenceCall = Pal::Result (*)(void*, void*, uint64_t);
    using WaitIdle = Pal::Result (*)(void*);
    struct PendingFence {
        OwnedPalObject queue;
        std::shared_ptr<ExternalSemaphore> semaphore;
        ~PendingFence() {
            if (!RtlDllShutdownInProgress() && (!queue.object || queue.destroy)) queue.reset();
        }
    };
    std::unique_ptr<PendingFence> pending(new (std::nothrow) PendingFence);
    if (!pending) return Pal792OutOfMemory;
    pending->semaphore = sem;
    auto& q = pending->queue;
    const auto mod = sem->module;
    auto rc = WithSession(sem->session, [&](ResourceState& state) -> int {
        if (sem->ordinal >= state.count) return Pal792BadDevice;
        auto& dev = state.devices[sem->ordinal];
        LegacyQueueCreateInfo info{};
        return CreateOwnedObject(dev, &info, dev.calls.get_queue_size, dev.calls.create_queue, rva::DestroyQueue, q);
    });
    if (rc != Pal792Ok) return rc;
    const auto fenceEntry = ReadObjectMethod(q.object, mod, (signal ? 4 : 5) * sizeof(void*));
    const auto idleEntry = ReadObjectMethod(q.object, mod, 3 * sizeof(void*));
    if (!(signal ? queueSignal : queueWait).Matches(mod, fenceEntry) ||
        !rva::QueueWaitIdle.Matches(mod, idleEntry)) return Pal792DriverUnavailable;
    // Each ROCclr stream already serializes its own submissions on a worker. Use an
    // independent physical queue for this fence so another stream can satisfy the wait.
    // No registry lock or shared compute queue is held while PAL waits on WDDM.
    const auto submit = reinterpret_cast<FenceCall>(fenceEntry)(q.object, sem->native.object, value);
    const auto idle = reinterpret_cast<WaitIdle>(idleEntry)(q.object);
    if (idle != Pal::Result::Success) {
        // GPU completion is unknown; the queue and imported semaphore must stay resident.
        pending.release();
        GetResourceState().quarantined.store(true);
        return Pal792CompletionUnknown;
    }
    return submit == Pal::Result::Success ? Pal792Ok : Pal792OperationFailed;
}
}
