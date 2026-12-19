#pragma once

#include <CL/cl.h>
#include <cstddef>
#include <cstdint>
#include <memory>

namespace Pal792Clr::Official {
// Copies address texels in one native 2D R32_UINT subresource. The caller hands
// over a COMMON-state texture after synchronizing any work from other APIs.
class Win32SharedImage {
 public:
  static cl_int Open(uint32_t luidLow, int32_t luidHigh, void* ntHandle,
                     std::shared_ptr<Win32SharedImage>& out);
  ~Win32SharedImage();
  cl_int read(unsigned mip, size_t x, size_t y, size_t z, size_t width, size_t height,
              size_t depth, void* host, size_t rowPitch, size_t slicePitch);
  cl_int write(unsigned mip, size_t x, size_t y, size_t z, size_t width, size_t height,
               size_t depth, const void* host, size_t rowPitch, size_t slicePitch);

 private:
  struct State;
  explicit Win32SharedImage(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};
}
