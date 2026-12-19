#pragma once
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <string_view>

namespace Pal792Clr::Official {
// These eight kernels only access storage named by their HIP pointer arguments. The image
// digest prevents code with an identical exported name but different side effects from opting in.
inline bool auditedBatchImage(void* image, size_t bytes) {
  if (bytes != 51120 || !image) return false;
  constexpr std::array<UCHAR, 32> expected{
      0xc7,0x88,0xf2,0x55,0x8b,0xdb,0xad,0x8b,0x52,0x40,0xeb,0x6c,0xf2,0x52,0x42,0x04,
      0xd4,0x0a,0x7a,0x29,0x56,0x6b,0x19,0x64,0x83,0xf5,0x76,0xaf,0x58,0x8c,0x4d,0x8a};
  decltype(expected)::value_type hash[expected.size()]{};
  const auto status = BCryptHash(BCRYPT_SHA256_ALG_HANDLE, nullptr, 0, static_cast<PUCHAR>(image),
                                 static_cast<ULONG>(bytes), hash, static_cast<ULONG>(expected.size()));
  return status == 0 && std::equal(expected.begin(), expected.end(), hash);
}
inline bool auditedBatchSymbol(std::string_view name) {
  constexpr std::array<std::string_view, 8> symbols{
    "_ZN6strata7kernels12_GLOBAL__N_111silu_kernelEPfx",
    "_ZN6strata7kernels12_GLOBAL__N_110add_kernelEPfPKfx",
    "_ZN6strata7kernels12_GLOBAL__N_124rms_norm_weighted_kernelEPfPKfxxf",
    "_ZN6strata7kernels12_GLOBAL__N_115gdn_gate_kernelEPKfS3_S3_Pfx",
    "_ZN6strata7kernels12_GLOBAL__N_114to_bf16_kernelEPKfPtx",
    "_ZN6strata7kernels12_GLOBAL__N_123embedding_gather_kernelEPKhPKfS5_xiiiPf",
    "_ZN6strata7kernels12_GLOBAL__N_113to_f16_kernelEPKfPtx",
    "_ZN6strata7kernels12_GLOBAL__N_112scale_kernelEPfxf",
  };
  return std::find(symbols.begin(), symbols.end(), name) != symbols.end();
}
}
