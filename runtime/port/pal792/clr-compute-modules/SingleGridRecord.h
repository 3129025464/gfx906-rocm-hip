#pragma once
#include "Pal792Module.h"
#include <cstddef>
#include <cstdint>
#include <cstring>

namespace pal792_grid {
// AMD ROCclr Device::MGSyncInfo, populated as in its single-device cooperative dispatch.
// hipModuleLaunchCooperativeKernel leaves all multi-device launch fields at their zero defaults.
struct SyncInfo {
    uint64_t mgs;
    uint32_t grid_id, num_grids;
    uint64_t prev_sum, all_sum;
    uint32_t sgs[2], num_wg;
};
static_assert(sizeof(SyncInfo) == 48 && offsetof(SyncInfo, sgs) == 32 && offsetof(SyncInfo, num_wg) == 40);
constexpr size_t RecordBytes = 64;  // ROCr allocKernArg(kSGInfoSize, 64).

// The caller holds the adapter submission lock and supplies only the module-argument arena
// created on that adapter. No application-provided pointer or buffer determines the sync VA.
inline bool Bind(const Pal792LaunchGeometry& geometry, uint32_t pointer_offset, uint32_t kernarg_bytes,
                 uint64_t arena_base, size_t record_offset, uint8_t* arguments, size_t bytes) {
    if (!arguments || !arena_base || (arena_base % RecordBytes) || (record_offset % RecordBytes) ||
        geometry.dimensions == 0 || geometry.dimensions > 3 || kernarg_bytes > record_offset ||
        pointer_offset > kernarg_bytes || sizeof(uint64_t) > kernarg_bytes - pointer_offset ||
        record_offset > bytes || RecordBytes > bytes - record_offset || bytes > UINT64_MAX - arena_base) return false;
    uint32_t groups = 1;
    for (unsigned axis = 0; axis < geometry.dimensions; ++axis) {
        const uint32_t extent = geometry.grid[axis], block = geometry.block[axis];
        if (!extent || !block || extent % block) return false;
        const uint32_t count = extent / block;
        if (count > UINT32_MAX / groups) return false;
        groups *= count;
    }
    SyncInfo info{};
    info.num_wg = groups;
    const uint64_t sync_va = arena_base + record_offset;
    std::memset(arguments + record_offset, 0, RecordBytes);
    // Copy members only. The end padding of SyncInfo has no specified value.
    std::memcpy(arguments + record_offset, &info, offsetof(SyncInfo, num_wg) + sizeof(info.num_wg));
    std::memcpy(arguments + pointer_offset, &sync_va, sizeof(sync_va));
    return true;
}
}
