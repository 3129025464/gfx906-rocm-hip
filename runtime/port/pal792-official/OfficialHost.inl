// This file runs inside the verified Windows PAL resource session. SVM options come
// from the 7.2.1 ROCclr owner; HIP version numbers and buffer sizes are not flags.
#include "Host.hpp"
#include <cstddef>
#include <cstdio>

namespace {
using Pal792Clr::Official::HostOptions;
constexpr uint64_t SvmPage = 4096;  // rocclr/device/pal/palresource.hpp: MaxGpuAlignment
static_assert(sizeof(Pal::GpuMemoryCreateFlags) == 8);
static_assert(offsetof(Pal::SvmGpuMemoryCreateInfo, size) == 8);
static_assert(offsetof(Pal::SvmGpuMemoryCreateInfo, alignment) == 16);
static_assert(offsetof(Pal::SvmGpuMemoryCreateInfo, pReservedGpuVaOwner) == 24);

// The private Windows PAL drivers use a different IDevice vtable. Limit the
// translation to the two factories; the SDK and PAL descriptor types stay apart.
struct HostFactory {
    size_t sizeOffset, createOffset;
    rva::Pair sizeRva, createRva;
};
constexpr HostFactory SvmFactory{0x198, 0x1a0, rva::GetSvmGpuMemorySize, rva::CreateSvmGpuMemory};
constexpr HostFactory PinFactory{0x188, 0x190, rva::GetPinnedGpuMemorySize, rva::CreatePinnedGpuMemory};

template<typename Info>
int PublishHostObject(ResourceState& state, uint32_t ordinal, const HostFactory& factory,
                      const Info& info, uint64_t requested, uint64_t expectedVa, bool cpuAccessible,
                      Pal792Buffer* out, uint64_t* va) {
    auto& device = state.devices[ordinal];
    auto module = device.calls.module;
    auto query = ReadObjectMethod(device.device, module, factory.sizeOffset);
    auto create = ReadObjectMethod(device.device, module, factory.createOffset);
    if (!factory.sizeRva.Matches(module, query) || !factory.createRva.Matches(module, create)) return Pal792DriverUnavailable;
    if (!state.next_id) return Pal792OutOfMemory;
    const auto id = state.next_id++;
    auto entry = state.buffers.try_emplace(id).first;
    auto& buffer = entry->second;
    buffer.device_index = ordinal;
    int status = CreateOwnedObject(device, &info, reinterpret_cast<DeviceCalls::SizeCall>(query),
                                   reinterpret_cast<DeviceCalls::CreateCall>(create), rva::DestroyGpuMemory, buffer.native);
    if (status == Pal792Ok) {
        // The verified IGpuMemory descriptor prefix (GPU VA, allocation size).
        std::array<uint64_t, 2> desc{};
        std::memcpy(desc.data(), static_cast<std::byte*>(buffer.native.object) + sizeof(void*), sizeof(desc));
        const auto base = desc[0];
        constexpr auto vaLimit = uint64_t{1} << 48;
        if (!base || base % SvmPage || base >= vaLimit || desc[1] > vaLimit - base ||
            desc[1] < info.size || (expectedVa && expectedVa != base) ||
            (cpuAccessible && !IsWritableRange(reinterpret_cast<void*>(base), info.size))) {
            status = Pal792OperationFailed;
        } else {
            Pal::GpuMemoryRef ref{};
            ref.pGpuMemory = static_cast<Pal::IGpuMemory*>(buffer.native.object);
            if (device.add(device.device, 1, &ref, static_cast<Pal::IQueue*>(device.queue.object),
                           Pal::GpuMemoryRefCantTrim) == Pal::Result::Success) {
                buffer.resident = true;
                buffer.requested = requested;
                buffer.gpu_va = base;
                buffer.mapping = ReadMemoryCalls(buffer.native.object, ordinal, module);
                *out = id;
                *va = base;
                return Pal792Ok;
            }
            status = Pal792OperationFailed;
        }
    }
    DropBuffer(device, buffer);
    state.buffers.erase(entry);
    return status;
}

int NewSvm(ResourceState& state, uint32_t ordinal, uint64_t bytes, Pal792Buffer owner,
           HostOptions options, Pal792Buffer* out, uint64_t* va) {
    if (ordinal >= state.count) return Pal792BadDevice;
    if (!bytes || !out || !va || bytes > UINT64_MAX - (SvmPage - 1)) return Pal792BadArgument;
    Pal::SvmGpuMemoryCreateInfo descriptor{};
    descriptor.size = (bytes + SvmPage - 1) & ~(SvmPage - 1);
    descriptor.alignment = SvmPage;
    descriptor.flags.gl2Uncached = options.atomic;
    descriptor.flags.interprocess = options.interprocess;
    uint64_t ownerVa = 0;
    if (owner) {
        auto root = state.buffers.find(owner);
        if (root == state.buffers.end() || !root->second.resident || root->second.svmPeer ||
            root->second.device_index == ordinal ||
            root->second.requested != bytes) return Pal792BadHandle;
        descriptor.flags.useReservedGpuVa = true;
        descriptor.pReservedGpuVaOwner = static_cast<Pal::IGpuMemory*>(root->second.native.object);
        ownerVa = root->second.gpu_va;
    }
    const int status = PublishHostObject(state, ordinal, SvmFactory, descriptor, bytes, ownerVa, true, out, va);
    if (status == Pal792Ok && owner) state.buffers.at(*out).svmPeer = true;
    return status;
}

#include "HostPairAlloc.inl"

int PinPages(ResourceState& state, uint32_t ordinal, void* address, uint64_t bytes,
             Pal792Buffer* out, uint64_t* va) {
    if (ordinal >= state.count) return Pal792BadDevice;
    if (!address || !bytes || !out || !va || (uintptr_t(address) | bytes) % SvmPage) return Pal792BadArgument;
    Pal::PinnedGpuMemoryCreateInfo descriptor{};
    descriptor.pSysMem = address;
    descriptor.size = bytes;
    descriptor.vaRange = Pal::VaRange::Default;
    return PublishHostObject(state, ordinal, PinFactory, descriptor, bytes, 0, false, out, va);
}

// Used by the existing WDDM cross-device staging allocator within this TU.
int CreateHostResource(ResourceState& state, uint32_t device, uint64_t bytes, Pal792Buffer owner,
                       bool atomic, void* pages, Pal792Buffer* out, uint64_t* va) {
    return pages ? PinPages(state, device, pages, bytes, out, va)
                 : NewSvm(state, device, bytes, owner, {atomic, false}, out, va);
}
}

namespace Pal792Clr::Official {
int AllocateHost(Pal792Session session, uint32_t device, uint64_t bytes, Pal792Buffer owner,
                 HostOptions options, Pal792Buffer* out, uint64_t* va) {
    return WithSession(session, [&](ResourceState& state) { return AllocateCachedHostPair(state, device, bytes, owner, options, out, va); });
}
int RegisterHost(Pal792Session session, uint32_t device, void* pages, uint64_t bytes, Pal792Buffer* out, uint64_t* va) {
    return WithSession(session, [&](ResourceState& state) { return PinPages(state, device, pages, bytes, out, va); });
}
}
