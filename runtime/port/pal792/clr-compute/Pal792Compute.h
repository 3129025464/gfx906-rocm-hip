#pragma once

#include <cstdint>

// Private diagnostic ABI for the Windows gfx906 port. Each call runs the fixed
// 7.2.1 HIPRTC kernel out[i] = 2 * in[i] + 1 on the selected physical adapter.
// Supported count is 1..256. Failed calls leave the caller's output untouched.
namespace Pal792Compute {
enum Status : int {
    Success, InvalidArgument, DriverUnavailable, OutOfMemory, PlatformFailure,
    ComputeFailure, CompletionUnknown, InvalidDevice
};
using Transform = Status (*)(std::uint32_t ordinal, const float* input, float* output,
                             std::uint32_t count) noexcept;
}
