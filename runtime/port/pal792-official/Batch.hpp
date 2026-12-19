#pragma once
#include "Pal792Module.h"
#include <array>
#include <cstddef>
#include <memory>

namespace amd { class Command; class Device; class NDRangeKernelCommand; }
namespace Pal792Clr::Official {
// The pointers to scalar argument bytes live in retained ROCclr commands until the PAL fence returns.
struct PreparedLaunch {
  static constexpr size_t inlineCapacity = 24;
  std::array<Pal792KernelArg, inlineCapacity> inlineArgs{};
  std::unique_ptr<Pal792KernelArg[]> overflow;
  Pal792ModuleBatchItem item{};
};
class KernelBatch {
 public:
  static bool eligible(const amd::Device& dev, const amd::Command& command);
  bool add(const amd::Device& dev, amd::Command& command);
  bool full() const { return count_ == Pal792MaxBatchItems; }
  size_t count() const { return count_; }
  amd::NDRangeKernelCommand& command(size_t index) const { return *commands_[index]; }
  void submit(const amd::Device& dev);
 private:
  std::array<PreparedLaunch, Pal792MaxBatchItems> launches_{};
  std::array<amd::NDRangeKernelCommand*, Pal792MaxBatchItems> commands_{};
  Pal792Session session_ = 0;
  size_t count_ = 0;
};
}
