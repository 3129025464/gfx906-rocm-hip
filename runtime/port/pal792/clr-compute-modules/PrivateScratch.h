#pragma once
#include <algorithm>
#include <cstdint>

namespace pal792_scratch {
// ROCclr pal/palkernel.cpp::setWorkGroupInfo and pal/paldevice.cpp::allocScratch.
// gfx906 has four SIMDs per CU with 256 wave64 vector registers per SIMD. The PAL
// CLR limits scratch occupancy to 32 waves/CU and aligns each ring to 64 KiB.
inline constexpr uint32_t wave_lanes = 64;
inline constexpr uint32_t ring_alignment = 64 * 1024;
inline constexpr uint32_t max_lane_bytes = ((1u << 21) - 256) / wave_lanes * sizeof(uint32_t);
inline bool RingBytes(uint32_t fixed_lane_bytes, uint32_t used_vgprs, uint32_t available_cus,
                      uint32_t& result) noexcept {
    result = 0;
    if (!fixed_lane_bytes) return true;
    if (!available_cus || available_cus > 64 || !used_vgprs || used_vgprs > 256 ||
        fixed_lane_bytes > max_lane_bytes) return false;
    const uint32_t aligned_lane = (fixed_lane_bytes + 15u) & ~15u;
    const uint32_t waves = (std::min)(32u, (256u / used_vgprs) * 4u);
    const uint64_t raw = uint64_t{aligned_lane} * wave_lanes * waves * available_cus;
    const uint64_t aligned = (raw + ring_alignment - 1u) & ~uint64_t{ring_alignment - 1u};
    // Both the PAL register view and its dispatch ABI carry a 32-bit ring size.
    if (!aligned || aligned > 3ull * 1024 * 1024 * 1024) return false;
    result = static_cast<uint32_t>(aligned);
    return true;
}
}
