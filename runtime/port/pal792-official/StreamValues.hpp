#pragma once
#include "Memory.hpp"
#include "Pal792Module.h"

namespace amd { class StreamOperationCommand; class BatchMemoryOperationCommand; }
namespace Pal792Clr::Official {
class StreamValues final {
 public:
  ~StreamValues();
  cl_int run(const amd::Device&, amd::StreamOperationCommand&);
  cl_int run(const amd::Device&, amd::BatchMemoryOperationCommand&);
 private:
  int initialize(const Memory&);
  void reset();
  cl_int operation(const Memory&, size_t offset, size_t width, bool wait,
                   uint64_t value, uint32_t flags, uint64_t mask);
  Pal792ModuleApi modules_{};
  Pal792ResourceApi resources_{};
  Pal792Session session_{};
  Pal792Program program_{};
  Pal792Function update_{}, test_{};
  Pal792Buffer result_{};
};
}
