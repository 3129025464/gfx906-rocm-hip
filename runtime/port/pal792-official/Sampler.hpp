#pragma once
#include "Memory.hpp"
#include "platform/context.hpp"
#include "platform/sampler.hpp"
#include <array>

// AMD's Vega register fields and encodings used by ROCr ImageManagerAi.
#if !defined(LITTLEENDIAN_CPU)
#define LITTLEENDIAN_CPU
#define STRATA_UNDEF_SAMPLER_ENDIAN
#endif
#include "../src/projects/rocr-runtime/runtime/hsa-runtime/image/resource_ai.h"
#ifdef STRATA_UNDEF_SAMPLER_ENDIAN
#undef STRATA_UNDEF_SAMPLER_ENDIAN
#undef LITTLEENDIAN_CPU
#endif

namespace Pal792Clr::Official {
class Sampler final : public amd::device::Sampler {
 public:
  static bool Create(const amd::Sampler& owner, const Session& session, uint32_t ordinal,
                     amd::device::Sampler** out) {
    using namespace rocr::image;
    if (!out) return false;
    *out = nullptr;
    auto result = std::unique_ptr<Sampler>(new (std::nothrow) Sampler);
    if (!result) return false;
    auto mode = [](cl_addressing_mode address) -> SQ_TEX_CLAMP {
      switch (address) {
        case CL_ADDRESS_CLAMP_TO_EDGE: return SQ_TEX_CLAMP_LAST_TEXEL;
        case CL_ADDRESS_REPEAT: return SQ_TEX_WRAP;
        case CL_ADDRESS_MIRRORED_REPEAT: return SQ_TEX_MIRROR;
        default: return SQ_TEX_CLAMP_BORDER;  // ROCclr PAL maps CL_ADDRESS_NONE to border.
      }
    };
    SQ_IMG_SAMP_WORD0 w0{};
    w0.bits.CLAMP_X = mode(owner.addressingMode(0));
    w0.bits.CLAMP_Y = mode(owner.addressingMode(1));
    w0.bits.CLAMP_Z = mode(owner.addressingMode(2));
    w0.bits.FORCE_UNNORMALIZED = !owner.normalizedCoords();
    SQ_IMG_SAMP_WORD1 w1{};
    w1.bits.MAX_LOD = 4095;  // 8.4 fixed point, as in ROCr ImageManagerAi.
    SQ_IMG_SAMP_WORD2 w2{};
    const auto linear = owner.filterMode() == CL_FILTER_LINEAR;
    w2.bits.XY_MAG_FILTER = w2.bits.XY_MIN_FILTER = linear ? SQ_TEX_XY_FILTER_BILINEAR : SQ_TEX_XY_FILTER_POINT;
    w2.bits.Z_FILTER = linear ? SQ_TEX_Z_FILTER_LINEAR : SQ_TEX_Z_FILTER_NONE;
    w2.bits.MIP_FILTER = owner.mipFilter() == CL_FILTER_LINEAR ? SQ_TEX_MIP_FILTER_LINEAR :
                         owner.mipFilter() == CL_FILTER_NEAREST ? SQ_TEX_MIP_FILTER_POINT : SQ_TEX_MIP_FILTER_NONE;
    SQ_IMG_SAMP_WORD3 w3{};
    w3.bits.BORDER_COLOR_TYPE = SQ_TEX_BORDER_COLOR_TRANS_BLACK;
    result->descriptor_ = {w0.u32All, w1.u32All, w2.u32All, w3.u32All};
    result->storage_.reset(Memory::CreatePrivate(session, ordinal, sizeof(result->descriptor_), 16));
    if (!result->storage_ || result->storage_->write(0, result->descriptor_.data(), sizeof(result->descriptor_)) != Pal792Ok)
      return false;
    result->hwSrd_ = result->storage_->virtualAddress();
    result->hwState_ = reinterpret_cast<address>(result->descriptor_.data());
    *out = result.release();
    return true;
  }
 private:
  alignas(16) std::array<uint32_t, 8> descriptor_{}; // HIP copies the full 32-byte sampler ABI.
  std::unique_ptr<Memory> storage_;
};
}
