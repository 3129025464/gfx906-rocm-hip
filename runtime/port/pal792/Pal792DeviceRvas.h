#pragma once

#include "Pal792ProviderId.h"

namespace Pal792::DeviceRvas {

// Only compare pointers the driver returns. The bridge identifies the loaded
// Windows HIP/COMGR pair before any private interface may be used.
struct Pair {
    std::uintptr_t layoutA;
    std::uintptr_t layoutB;

    constexpr std::uintptr_t ForLayout(ProviderId id) const noexcept {
        switch (id) {
        case ProviderId::LayoutA: return layoutA;
        case ProviderId::LayoutB: return layoutB;
        default: return 0;
        }
    }

    bool Matches(std::uintptr_t module, std::uintptr_t address) const noexcept {
        if (address <= module) return false;
        return address - module == ForLayout(ProviderForModule(module));
    }
};

inline constexpr Pair DeviceTable{0x9a6680, 0x8a42c0};
inline constexpr Pair ComputeBufferTable{0x9e54c0, 0x8e24d0};
inline constexpr Pair GetProperties{0x4ffa10, 0x4b0e40};
inline constexpr Pair GetPublicSettings{0x4f6310, 0x4a7930};
inline constexpr Pair CommitSettingsAndInit{0x4f0a00, 0x4a1fa0};
inline constexpr Pair Finalize{0x4fe0e0, 0x4af3d0};
inline constexpr Pair Cleanup{0x4fabf0, 0x4abef0};
inline constexpr Pair GetGpuMemoryHeapProperties{0x4f3f30, 0x4a5570};
inline constexpr Pair AddGpuMemoryReferences{0x4fa670, 0x4ab970};
inline constexpr Pair RemoveGpuMemoryReferences{0x5051c0, 0x4b6600};
inline constexpr Pair ResetFences{0x4f84f0, 0x4a9800};
inline constexpr Pair WaitForFences{0x4f95c0, 0x4aa8c0};
inline constexpr Pair GetQueueSize{0x4f6370, 0x4a7990};
inline constexpr Pair CreateQueue{0x4f1fc0, 0x4a3560};
inline constexpr Pair GetGpuMemorySize{0x4f3f80, 0x4a55c0};
inline constexpr Pair CreateGpuMemory{0x4f15d0, 0x4a2b70};
inline constexpr Pair GetPinnedGpuMemorySize{0x4f44c0, 0x4a5af0};
inline constexpr Pair CreatePinnedGpuMemory{0x4f1ec0, 0x4a3460};
inline constexpr Pair GetSvmGpuMemorySize{0x4f6610, 0x4a7c30};
inline constexpr Pair CreateSvmGpuMemory{0x4f2150, 0x4a36f0};
inline constexpr Pair GetFenceSize{0x4ff400, 0x4b0830};
inline constexpr Pair CreateFence{0x4fb810, 0x4acb10};
inline constexpr Pair GetCmdAllocatorSize{0x4f3cf0, 0x4a5330};
inline constexpr Pair CreateCmdAllocator{0x4f0ba0, 0x4a2140};
inline constexpr Pair GetCmdBufferSize{0x4f3d00, 0x4a5340};
inline constexpr Pair CreateCmdBuffer{0x4f0c60, 0x4a2200};
inline constexpr Pair QueryWorkStationCaps{0x504d70, 0x4b61b0};
inline constexpr Pair DestroyQueue{0x5739b0, 0x524ab0};
inline constexpr Pair QueueSubmit{0x572500, 0x523600};
inline constexpr Pair QueueWaitIdle{0x6ac780, 0x65c320};
inline constexpr Pair DestroyGpuMemory{0x4fc060, 0x4ad360};
inline constexpr Pair MapMemory{0x531ff0, 0x4e3090};
inline constexpr Pair UnmapMemory{0x5322b0, 0x4e3350};
inline constexpr Pair DestroyCmdAllocator{0x533950, 0x4e49f0};
inline constexpr Pair DestroyCmdBuffer{0x590a30, 0x541b70};
inline constexpr Pair BeginCmdBuffer{0x62d5d0, 0x5de1f0};
inline constexpr Pair EndCmdBuffer{0x6bff10, 0x66fac0};
inline constexpr Pair ResetCmdBuffer{0x6c0060, 0x66fc10};
inline constexpr Pair CmdBarrier{0x62da30, 0x5de650};
inline constexpr Pair DestroyFence{0x569770, 0x51a870};
inline constexpr Pair CmdDispatchAql{0x62b320, 0x5dbf70};

} // namespace Pal792::DeviceRvas
