#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <type_traits>

namespace pal57 {
// The hash-pinned 23.Q4 AMD provider's kernel-to-kernel barrier. The 5.7.1 CLR
// addBarrier(MemDependency, false) caller uses HwPipePostCs -> HwPipePreCs and
// a global shader-read/write cache transition (rocclr/device/pal/palvirtual.hpp).
// In that provider the wrapper at RVA 0x45a4c0 constructs exactly these bytes
// before calling ICmdBuffer vtable +0x120. The image fields are unused with
// a null image, but keep their original representation for this older ABI.
struct alignas(8) ShaderCacheTransition {
    std::uint32_t source_cache = 6;
    std::uint32_t destination_cache = 6;
    std::array<std::byte, 32> image_and_range{};
    std::uint32_t image_layout_fields = 0x08000008;
    std::array<std::byte, 12> remaining_image_fields{};
};

struct ComputeBarrierInfo {
    std::uint32_t wait_point = 1;
    std::uint32_t pipe_point_count = 1;
    const std::uint32_t* pipe_points = nullptr;
    std::array<std::byte, 32> event_and_target_waits{};
    std::uint32_t transition_count = 1;
    std::uint32_t padding = 0;
    const ShaderCacheTransition* transitions = nullptr;
    std::uint32_t global_source_cache = 0;
    std::uint32_t global_destination_cache = 0;
    std::uint32_t reason = 0xc0000000;
    std::uint32_t reserved = 0;
};

using ComputeBarrierCall = void (*)(void*, const ComputeBarrierInfo&);
inline constexpr std::size_t ComputeBarrierSlot = 0x120;

inline void RecordComputeBarrier(ComputeBarrierCall record, void* command_buffer) {
    const std::uint32_t after_compute = 5;
    const ShaderCacheTransition transition{};
    ComputeBarrierInfo info{};
    info.pipe_points = &after_compute;
    info.transitions = &transition;
    record(command_buffer, info);
}

static_assert(std::is_standard_layout_v<ShaderCacheTransition> && sizeof(ShaderCacheTransition) == 0x38);
static_assert(offsetof(ShaderCacheTransition, image_layout_fields) == 0x28);
static_assert(std::is_standard_layout_v<ComputeBarrierInfo> && sizeof(ComputeBarrierInfo) == 0x50);
static_assert(offsetof(ComputeBarrierInfo, pipe_points) == 0x08);
static_assert(offsetof(ComputeBarrierInfo, transition_count) == 0x30);
static_assert(offsetof(ComputeBarrierInfo, transitions) == 0x38);
static_assert(offsetof(ComputeBarrierInfo, reason) == 0x48);
} // namespace pal57
