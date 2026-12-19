#pragma once

#include <cstddef>
#include <cstdint>
#include <type_traits>

// ABI recovered from AMD 23.Q4 amdhip64.dll, SHA-256
// de227a4ff37c95155bb39ccf129747578a0aa1fd47360115743c3924d679fc93.
// The call at RVA 0x47ca5d passes this block by reference. Pointer targets are
// the HSA dispatch packet and legacy amd_kernel_code_t, respectively.
namespace pal57 {

struct DispatchAqlParams {
    const void* pAqlPacket;
    std::uint64_t scratchAddr;
    std::uint32_t scratchSize;
    std::uint32_t scratchOffset;
    const void* pCpuAqlCode;
    std::uint64_t hsaQueueVa;
    std::uint32_t wavesPerSh;
    bool useAtc;
    std::uint64_t kernargSegmentSize;
    std::uint32_t workitemPrivateSegmentSize;
};

// This is an object field containing a function pointer, not an ICmdBuffer
// virtual method slot. Its target still needs validation on a created buffer.
inline constexpr std::size_t DispatchAqlFunctionOffset = 0x78;

static_assert(sizeof(void*) == 8);
static_assert(sizeof(bool) == 1);
static_assert(std::is_standard_layout_v<DispatchAqlParams>);
static_assert(alignof(DispatchAqlParams) == 8);
static_assert(sizeof(DispatchAqlParams) == 0x40);
static_assert(offsetof(DispatchAqlParams, pAqlPacket) == 0x00);
static_assert(offsetof(DispatchAqlParams, scratchAddr) == 0x08);
static_assert(offsetof(DispatchAqlParams, scratchSize) == 0x10);
static_assert(offsetof(DispatchAqlParams, scratchOffset) == 0x14);
static_assert(offsetof(DispatchAqlParams, pCpuAqlCode) == 0x18);
static_assert(offsetof(DispatchAqlParams, hsaQueueVa) == 0x20);
static_assert(offsetof(DispatchAqlParams, wavesPerSh) == 0x28);
static_assert(offsetof(DispatchAqlParams, useAtc) == 0x2c);
static_assert(offsetof(DispatchAqlParams, kernargSegmentSize) == 0x30);
static_assert(offsetof(DispatchAqlParams, workitemPrivateSegmentSize) == 0x38);

}  // namespace pal57
