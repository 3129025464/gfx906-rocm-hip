#pragma once

#include <CL/cl.h>
#include <array>
#include <atomic>
#include <cstdint>
#include <mutex>

namespace amd {

// A queue owns the failures of completed PAL commands. Keep counts by public error category,
// so repeated failures take constant space and no failed command or GPU allocation is retained.
class StreamErrors {
 public:
  bool publish(std::atomic<int32_t>& eventStatus, int32_t& expected, cl_int error,
               uint64_t& eventGeneration) {
    std::lock_guard<std::mutex> guard(lock_);
    if (!eventStatus.compare_exchange_strong(expected, error, std::memory_order_relaxed)) {
      return false;
    }
    const auto code = classify(error);
    size_t index = 0;
    while (index < used_ && entries_[index].code != code) ++index;
    if (index == used_) entries_[used_++] = {code, 0};
    ++entries_[index].count;
    eventGeneration = generation_;
    return true;
  }

  // The synchronous memcpy API already reports this particular command's error to its caller.
  void acknowledge(cl_int error, uint64_t& eventGeneration) {
    std::lock_guard<std::mutex> guard(lock_);
    if (eventGeneration != generation_) return;
    eventGeneration = 0;
    const auto code = classify(error);
    for (size_t i = 0; i < used_; ++i) {
      if (entries_[i].code != code) continue;
      if (--entries_[i].count == 0) {
        for (size_t j = i + 1; j < used_; ++j) entries_[j - 1] = entries_[j];
        --used_;
      }
      return;
    }
  }

  cl_int read(bool consume) {
    std::lock_guard<std::mutex> guard(lock_);
    if (used_ == 0) return CL_SUCCESS;
    const cl_int result = entries_[0].code;
    if (consume) {
      used_ = 0;
      ++generation_;
    }
    return result;
  }

 private:
  // These categories match the HIP conversion at the synchronization boundary.
  // Keep the original error in Event::status(), including vendor-specific values.
  static cl_int classify(cl_int code) {
    switch (code) {
      case CL_INVALID_OPERATION: return CL_INVALID_OPERATION;
      case CL_INVALID_VALUE:
      case CL_INVALID_ARG_VALUE:
      case CL_INVALID_KERNEL_ARGS: return CL_INVALID_VALUE;
      case CL_OUT_OF_HOST_MEMORY:
      case CL_MEM_OBJECT_ALLOCATION_FAILURE: return CL_OUT_OF_HOST_MEMORY;
      case CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST: return CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST;
      default: return CL_OUT_OF_RESOURCES;
    }
  }

  struct Entry { cl_int code; uint64_t count; };
  std::mutex lock_;
  std::array<Entry, 5> entries_{};
  size_t used_ = 0;
  uint64_t generation_ = 1;
};

}  // namespace amd
