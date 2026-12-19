#include "StreamValues.hpp"
#include "platform/command.hpp"
#include <hip/hip_runtime_api.h>
#include <algorithm>
#include <chrono>
#include <cstring>
#include <thread>
#include <winternl.h>

extern "C" NTSYSAPI BOOLEAN NTAPI RtlDllShutdownInProgress(void);

namespace Pal792Clr::Official {
namespace {
#include "StreamShader.inc"

bool validRange(const Memory* mem, size_t offset, size_t width) {
  return mem && (width == 4 || width == 8) && mem->contains(offset, width) &&
         ((mem->virtualAddress() + offset) % width == 0);
}
}

StreamValues::~StreamValues() { reset(); }

void StreamValues::reset() {
  if (!RtlDllShutdownInProgress()) {
    if (result_) resources_.release(session_, result_);
    if (program_) modules_.unload(session_, program_);
  }
  result_ = program_ = update_ = test_ = 0;
}

int StreamValues::initialize(const Memory& mem) {
  if (program_) return Pal792Ok;
  session_ = mem.sessionHandle();
  int status = strataPal792GetResourceInterface(1, sizeof(resources_), &resources_);
  if (status == Pal792Ok) status = strataPal792GetModuleInterface(1, sizeof(modules_), &modules_);
  if (status == Pal792Ok) status = modules_.load(session_, mem.ordinal(), streamShader, sizeof(streamShader), &program_);
  if (status == Pal792Ok) status = modules_.function(session_, program_, "gfx906_stream_update", &update_);
  if (status == Pal792Ok) status = modules_.function(session_, program_, "gfx906_stream_test", &test_);
  uint64_t address = 0;
  if (status == Pal792Ok) status = resources_.allocate(session_, mem.ordinal(), sizeof(uint32_t), &result_, &address);
  if (status != Pal792Ok) reset();
  return status;
}

cl_int StreamValues::operation(const Memory& mem, size_t offset, size_t width, bool wait,
                               uint64_t value, uint32_t flags, uint64_t mask) {
  if (initialize(mem) != Pal792Ok) return CL_OUT_OF_RESOURCES;
  Pal792KernelArg args[6]{};
  args[width == 4 ? 0 : 1] = {nullptr, 0, mem.handle(), mem.offset() + offset, width};
  args[2] = {&value, sizeof(value)};
  if (!wait) {
    uint32_t mode;
    switch (flags) {
      case ROCCLR_STREAM_WRITE_VALUE_DEFAULT: mode = 0; break;
      case ROCCLR_STREAM_WRITE_VALUE_INCREMENT: mode = 1; break;
      case ROCCLR_STREAM_WRITE_VALUE_DECREMENT: mode = 2; break;
      default: return CL_INVALID_VALUE;
    }
    args[3] = {&mode, sizeof(mode)};
    return modules_.launch_1d(session_, update_, 1, 1, args, 4) == Pal792Ok ? CL_SUCCESS : CL_OUT_OF_RESOURCES;
  }
  if (flags > ROCCLR_STREAM_WAIT_VALUE_NOR) return CL_INVALID_VALUE;
  args[3] = {&mask, sizeof(mask)};
  args[4] = {&flags, sizeof(flags)};
  args[5] = {nullptr, 0, result_, 0, sizeof(uint32_t)};
  for (;;) {
    if (modules_.launch_1d(session_, test_, 1, 1, args, 6) != Pal792Ok) return CL_OUT_OF_RESOURCES;
    uint32_t ready = 0;
    if (resources_.read(session_, result_, 0, &ready, sizeof(ready)) != Pal792Ok) return CL_OUT_OF_RESOURCES;
    if (ready) return CL_SUCCESS;
    // This non-direct ROCclr queue owns its worker; the adapter submission lock
    // has been released and another stream on this GPU can now satisfy the wait.
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

cl_int StreamValues::run(const amd::Device& dev, amd::StreamOperationCommand& cmd) {
  auto* mem = Memory::On(cmd.memory(), dev);
  if (!validRange(mem, cmd.offset(), cmd.sizeBytes())) return CL_INVALID_VALUE;
  return operation(*mem, cmd.offset(), cmd.sizeBytes(), cmd.type() == ROCCLR_COMMAND_STREAM_WAIT_VALUE,
                   cmd.value(), cmd.flags(), cmd.mask());
}

cl_int StreamValues::run(const amd::Device& dev, amd::BatchMemoryOperationCommand& cmd) {
  if (cmd.paramSize() != sizeof(hipStreamBatchMemOpParams) || !cmd.getParamPtr()) return CL_INVALID_VALUE;
  struct Entry { Memory* mem; size_t offset, width; bool wait; uint64_t value; uint32_t flags; };
  std::vector<Entry> entries;
  entries.reserve(cmd.count());
  for (size_t i = 0; i < cmd.count(); ++i) {
    hipStreamBatchMemOpParams p{};
    std::memcpy(&p, static_cast<const uint8_t*>(cmd.getParamPtr()) + i * sizeof(p), sizeof(p));
    bool wait, wide;
    switch (p.operation) {
      case hipStreamMemOpWaitValue32: wait = true; wide = false; break;
      case hipStreamMemOpWaitValue64: wait = true; wide = true; break;
      case hipStreamMemOpWriteValue32: wait = false; wide = false; break;
      case hipStreamMemOpWriteValue64: wait = false; wide = true; break;
      default: return CL_INVALID_VALUE;
    }
    const auto address = wait ? p.waitValue.address : p.writeValue.address;
    const auto flags = wait ? p.waitValue.flags : p.writeValue.flags;
    if ((wait && flags > ROCCLR_STREAM_WAIT_VALUE_NOR) || (!wait && flags != 0)) return CL_INVALID_VALUE;
    uint64_t value = wait ? (wide ? p.waitValue.value64 : p.waitValue.value) :
                            (wide ? p.writeValue.value64 : p.writeValue.value);
    size_t offset = 0;
    auto* owner = amd::MemObjMap::FindMemObj(reinterpret_cast<const void*>(address), &offset, &dev);
    auto* mem = owner ? Memory::On(*owner, dev) : nullptr;
    size_t width = wide ? 8 : 4;
    if (!validRange(mem, offset, width)) return CL_INVALID_VALUE;
    entries.push_back({mem, offset, width, wait, value, flags});
  }
  // Same serial order as ROCclr's __amd_rocclr_batchMemOp, including waits
  // inside a batch which must be satisfied by a different stream.
  for (const auto& entry : entries) {
    const auto result = operation(*entry.mem, entry.offset, entry.width, entry.wait, entry.value,
                                  entry.flags, UINT64_MAX);
    if (result != CL_SUCCESS) return result;
  }
  return CL_SUCCESS;
}
}
