#include "Pal792Host.h"

namespace {
bool CoherentFlagPagesEnabled() {
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("STRATA_PAL792_COHERENT_FLAGS", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    return enabled;
}

int CreateHostResource(ResourceState& state, uint32_t ordinal, uint64_t bytes,
                       Pal792Buffer owner, bool svm_atomics, void* cpu_pages, Pal792Buffer* out, uint64_t* gpu_va) {
    constexpr uint64_t page_size = 4096;
    constexpr uint64_t block_size = 65536;
    if (ordinal >= state.count || !state.next_id) return Pal792BadDevice;
    if (!out || !gpu_va || !bytes || bytes > UINT64_MAX - block_size ||
        (cpu_pages && ((reinterpret_cast<uintptr_t>(cpu_pages) | bytes) & (page_size - 1)))) return Pal792BadArgument;
    ResourceDevice& dev = state.devices[ordinal];
    const uint64_t length = cpu_pages ? bytes : (bytes + block_size - 1) & ~(block_size - 1);
    // In the 23.Q4 Windows device vtable the pinned and SVM pairs follow Get/CreateGpuMemory.
    const auto size_fn = ReadObjectMethod(dev.device, dev.calls.module, cpu_pages ? 0x188 : 0x198);
    const auto create_fn = ReadObjectMethod(dev.device, dev.calls.module, cpu_pages ? 0x190 : 0x1a0);
    const auto& size_rva = cpu_pages ? rva::GetPinnedGpuMemorySize : rva::GetSvmGpuMemorySize;
    const auto& create_rva = cpu_pages ? rva::CreatePinnedGpuMemory : rva::CreateSvmGpuMemory;
    if (!size_rva.Matches(dev.calls.module, size_fn) || !create_rva.Matches(dev.calls.module, create_fn))
        return Pal792DriverUnavailable;
    Pal::PinnedGpuMemoryCreateInfo pin{};
    Pal::SvmGpuMemoryCreateInfo svm{};
    uint64_t shared_va = 0;
    if (cpu_pages) {
        pin.pSysMem = cpu_pages;
        pin.size = length;
        pin.vaRange = Pal::VaRange::Default;
    } else {
        svm.size = length;
        svm.alignment = block_size;
        // ROCclr requests GL2-uncached SVM for SVM_ATOMICS. Limit the opt-in to original
        // 64-byte requests (verifier handshake words), before rounding to PAL's 64 KiB granularity.
        svm.flags.gl2Uncached = svm_atomics && bytes == 64 && CoherentFlagPagesEnabled();
        if (owner) {
            const auto it = state.buffers.find(owner);
            if (it == state.buffers.end() || it->second.device_index == ordinal ||
                it->second.requested != bytes) return Pal792BadHandle;
            svm.flags.useReservedGpuVa = 1;
            svm.pReservedGpuVaOwner = static_cast<Pal::IGpuMemory*>(it->second.native.object);
            shared_va = it->second.gpu_va;
        }
    }
    const auto id = state.next_id++;
    auto it = state.buffers.try_emplace(id).first;
    auto& buffer = it->second;
    const auto status = CreateOwnedObject(dev, cpu_pages ? static_cast<const void*>(&pin) : &svm,
        reinterpret_cast<DeviceCalls::SizeCall>(size_fn), reinterpret_cast<DeviceCalls::CreateCall>(create_fn),
        rva::DestroyGpuMemory, buffer.native);
    if (status != Pal792Ok) { state.buffers.erase(it); return status; }
    std::array<uint64_t, 3> desc{};
    std::memcpy(desc.data(), static_cast<const std::byte*>(buffer.native.object) + 8, sizeof(desc));
    const auto va = desc[0];
    constexpr uint64_t va_limit = 1ULL << 48;
    if (!va || va % page_size || desc[1] < length || va >= va_limit || desc[1] > va_limit - va ||
        (shared_va && shared_va != va) || (!cpu_pages && !IsWritableRange(reinterpret_cast<void*>(va), length))) {
        std::fprintf(stderr, "PAL host allocation descriptor rejected: device=%u requested=%llu va=%#llx size=%llu client=%llu shared=%#llx\n",
                     ordinal, bytes, va, desc[1], desc[2], shared_va);
        DropBuffer(dev, buffer); state.buffers.erase(it); return Pal792OperationFailed;
    }
    Pal::GpuMemoryRef ref{};
    ref.pGpuMemory = static_cast<Pal::IGpuMemory*>(buffer.native.object);
    if (dev.add(dev.device, 1, &ref, static_cast<Pal::IQueue*>(dev.queue.object),
                Pal::GpuMemoryRefCantTrim) != Pal::Result::Success) {
        DropBuffer(dev, buffer); state.buffers.erase(it); return Pal792OperationFailed;
    }
    buffer.resident = true;
    buffer.gpu_va = va;
    buffer.requested = bytes;
    buffer.device_index = ordinal;
    buffer.mapping = ReadMemoryCalls(buffer.native.object, ordinal, dev.calls.module);
    *out = id;
    *gpu_va = va;
    return Pal792Ok;
}
}

int Pal792CreateHostMemory(Pal792Session session, uint32_t ordinal, uint64_t bytes,
                           Pal792Buffer owner, bool svm_atomics, Pal792Buffer* out, uint64_t* gpu_va) {
    return WithSession(session, [&](ResourceState& state) {
        return CreateHostResource(state, ordinal, bytes, owner, svm_atomics, nullptr, out, gpu_va);
    });
}
int Pal792RegisterHostPages(Pal792Session session, uint32_t ordinal, void* address,
                            uint64_t bytes, Pal792Buffer* out, uint64_t* gpu_va) {
    if (!address) return Pal792BadArgument;
    return WithSession(session, [&](ResourceState& state) {
        return CreateHostResource(state, ordinal, bytes, 0, false, address, out, gpu_va);
    });
}
