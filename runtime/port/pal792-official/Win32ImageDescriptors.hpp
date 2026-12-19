#pragma once

#include <CL/cl.h>
#include <cstdint>
#include <memory>

namespace Pal792Clr::Official {
// Native gfx906 image descriptors for a dedicated 2D R32_UINT shared resource.
// Their base address belongs to this live mapping. A different mapping must
// establish its own address and residency before submitting a kernel.
class Win32ImageDescriptors {
 public:
  static cl_int Open(uint32_t luidLow, int32_t luidHigh, void* ntHandle,
                     unsigned width, unsigned height, unsigned levels,
                     std::shared_ptr<Win32ImageDescriptors>& out);
  ~Win32ImageDescriptors();
  cl_int describe(unsigned firstLevel, unsigned levelCount, bool storage, uint32_t out[8]);
  uint64_t address() const;

 private:
  struct State;
  explicit Win32ImageDescriptors(std::unique_ptr<State> state);
  std::unique_ptr<State> state_;
};
}

