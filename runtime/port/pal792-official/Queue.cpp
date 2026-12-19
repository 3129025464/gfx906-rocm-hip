#include "Memory.hpp"
#include "Win32SharedImage.hpp"
#include "DeviceHeap.hpp"
#include "ExtInterop.hpp"
#include "StreamValues.hpp"
#include "Pal792Fill.hpp"
#include "platform/command.hpp"
#include "platform/commandqueue.hpp"
#include "platform/memory.hpp"
#include "device/devhostcall.hpp"
#include <windows.h>
#include <winternl.h>
#include <cstring>

extern "C" NTSYSAPI BOOLEAN NTAPI RtlDllShutdownInProgress(void);

namespace Pal792Clr::Official {
namespace {
void finishStatus(amd::Command& cmd, int status) {
  if (status == Pal792BadArgument) cmd.setStatus(CL_INVALID_VALUE);
  else if (status != Pal792Ok) cmd.setStatus(CL_OUT_OF_RESOURCES);
}
bool capturing(amd::Command& cmd) {
  if (!cmd.getPktCapturingState()) return false;
  // PAL has no ROCr AQL command encoder. A request to record may never execute the work.
  // These commands have no enqueue reference for Event::setStatus to release.
  LogError("PAL received an unsupported AQL capture request");
  return true;
}
// BufferRect::start_ already includes the sub-allocation offset supplied by HIP.
// Check the final byte before submitting the first row, without overflowing size_t.
bool rectFits(const amd::BufferRect& r, const amd::Coord3D& n, size_t capacity) {
  if (r.start_ > capacity || n[0] > capacity - r.start_ || r.rowPitch_ < n[0]) return false;
  size_t room = capacity - r.start_ - n[0];
  if (n[2] > 1) {
    if (!r.slicePitch_ || n[2] - 1 > room / r.slicePitch_) return false;
    room -= (n[2] - 1) * r.slicePitch_;
  }
  return n[1] - 1 <= room / r.rowPitch_;
}

template<class Transfer>
int transferRect(const amd::BufferRect& src, size_t sourceBytes, const amd::BufferRect& dst,
                 size_t destinationBytes, const amd::Coord3D& n, Transfer transfer) {
  if (!n[0] || !n[1] || !n[2]) return Pal792Ok;
  if (!rectFits(src, n, sourceBytes) || !rectFits(dst, n, destinationBytes)) return Pal792BadArgument;
  const bool packedRows = src.rowPitch_ == n[0] && dst.rowPitch_ == n[0];
  const size_t bytes = packedRows ? n[0] * n[1] : n[0];
  if (packedRows && src.slicePitch_ == bytes && dst.slicePitch_ == bytes)
    return transfer(src.start_, dst.start_, bytes * n[2]);
  for (size_t z = 0; z < n[2]; ++z) {
    for (size_t y = 0; y < (packedRows ? 1 : n[1]); ++y) {
      int rc = transfer(src.offset(0, y, z), dst.offset(0, y, z), bytes);
      if (rc != Pal792Ok) return rc;
    }
  }
  return Pal792Ok;
}

#include "ImageTransfers.inl"

class Queue final : public amd::device::VirtualDevice {
 public:
  explicit Queue(amd::Device& dev) : VirtualDevice(dev) {}
  ~Queue() override {
    if (hostcallBuffer_ && !RtlDllShutdownInProgress()) {
      amd::disableHostcalls(hostcallBuffer_);
      device().svmFree(hostcallBuffer_);
    }
  }
  int prepareHostcall(uint64_t& address) {
    if (!hostcallBuffer_) {
      const auto& info = device().info();
      if (!info.wavefrontWidth_) return Pal792BadDevice;
      const uint32_t packets = info.maxComputeUnits_ * (info.maxThreadsPerCU_ / info.wavefrontWidth_);
      if (!packets) return Pal792BadDevice;
      auto* buffer = device().svmAlloc(device().context(), amd::getHostcallBufferSize(packets),
                                       amd::getHostcallBufferAlignment(),
                                       CL_MEM_SVM_FINE_GRAIN_BUFFER | CL_MEM_SVM_ATOMICS, nullptr);
      if (!buffer) return Pal792OutOfMemory;
      if (!amd::enableHostcalls(device(), buffer, packets)) {
        device().svmFree(buffer);
        return Pal792OperationFailed;
      }
      hostcallBuffer_ = buffer;
    }
    address = reinterpret_cast<uint64_t>(hostcallBuffer_);
    return Pal792Ok;
  }
  uint64_t getQueueID() override { return reinterpret_cast<uintptr_t>(this); }
  bool isFenceDirty() const override { return false; }  // V2 PAL calls currently return after a fence.
  void HiddenHeapInit() override {
    uint64_t address = 0;
    const int status = PrepareDeviceHeap(device(), address);
    if (status != Pal792Ok) LogPrintfError("Could not initialize the graph device heap (%d)", status);
  }
  void flush(amd::Command* list, bool) override {
    while (list) {
      auto* next = list->getNext();
      if (list->status() == CL_SUBMITTED) list->setStatus(CL_RUNNING);
      if (list->status() == CL_RUNNING) list->setStatus(CL_COMPLETE);
      list->release();
      list = next;
    }
  }
  void submitMarker(amd::Marker& cmd) override {
    if (AMD_DIRECT_DISPATCH && cmd.GetBatchHead()) flush(cmd.GetBatchHead(), true);
  }
#include "GraphCompletion.inl"
  void submitKernel(amd::NDRangeKernelCommand& cmd) override {
    if (!capturing(cmd)) SubmitModuleKernel(device(), cmd);
  }
  void submitReadMemory(amd::ReadMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    auto* src = Memory::ForTransfer(cmd.source(), device());
    if (src && cmd.type() == CL_COMMAND_READ_IMAGE) {
      auto* host = static_cast<unsigned char*>(cmd.destination());
      finishStatus(cmd, readImage(*src, cmd.origin(), cmd.size(), host, cmd.rowPitch(), cmd.slicePitch()));
    } else if (src && cmd.destination() && cmd.type() == CL_COMMAND_READ_BUFFER_RECT) {
      auto* host = static_cast<unsigned char*>(cmd.destination());
      finishStatus(cmd, transferRect(cmd.bufRect(), src->size(), cmd.hostRect(), SIZE_MAX - reinterpret_cast<uintptr_t>(host), cmd.size(),
        [&](size_t from, size_t to, size_t bytes) { return src->read(from, host + to, bytes); }));
    } else {
      finishStatus(cmd, src && cmd.type() == CL_COMMAND_READ_BUFFER ?
                   src->read(cmd.origin().c[0], cmd.destination(), cmd.size().c[0]) : Pal792BadArgument);
    }
  }
  void submitWriteMemory(amd::WriteMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    auto* dst = Memory::ForTransfer(cmd.destination(), device());
    if (dst && cmd.type() == CL_COMMAND_WRITE_IMAGE) {
      auto* host = static_cast<const unsigned char*>(cmd.source());
      finishStatus(cmd, writeImage(*dst, cmd.origin(), cmd.size(), host, cmd.rowPitch(), cmd.slicePitch()));
    } else if (dst && cmd.source() && cmd.type() == CL_COMMAND_WRITE_BUFFER_RECT) {
      const auto* host = static_cast<const unsigned char*>(cmd.source());
      finishStatus(cmd, transferRect(cmd.hostRect(), SIZE_MAX - reinterpret_cast<uintptr_t>(host), cmd.bufRect(), dst->size(), cmd.size(),
        [&](size_t from, size_t to, size_t bytes) { return dst->write(to, host + from, bytes); }));
    } else {
      finishStatus(cmd, dst && cmd.type() == CL_COMMAND_WRITE_BUFFER ?
                   dst->write(cmd.origin().c[0], cmd.source(), cmd.size().c[0]) : Pal792BadArgument);
    }
  }
  void submitCopyMemory(amd::CopyMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    copy(cmd);
  }
  void submitCopyMemoryP2P(amd::CopyMemoryP2PCommand& cmd) override { if (!capturing(cmd)) copy(cmd); }
  void submitBatchCopyMemory(amd::BatchCopyMemoryCommand& cmd) override {
    submitLinearBatch(cmd, cmd.copyOps(), [this](const amd::BatchCopyOp& op) -> int {
      auto* src = transferMemory(op.srcMemory);
      auto* dst = transferMemory(op.dstMemory);
      if (!src || !dst) return Pal792BadHandle;
      return copy(*src, *dst, op.srcOffset, op.dstOffset, op.size);
    });
  }
  void SubmitBatchWriteMemory(amd::BatchWriteMemoryCommand& cmd) override {
    submitLinearBatch(cmd, cmd.WriteOps(), [this](const amd::BatchWriteMemoryOp& op) -> int {
      auto* dst = transferMemory(op.dst_memory);
      if (!dst) return Pal792BadHandle;
      // For DuringApiCall pageable writes, src_host points into the command-owned snapshot.
      return dst->write(op.dst_offset, op.src_host, op.size);
    });
  }
  void SubmitBatchReadMemory(amd::BatchReadMemoryCommand& cmd) override {
    submitLinearBatch(cmd, cmd.ReadOps(), [this](const amd::BatchReadMemoryOp& op) -> int {
      auto* src = transferMemory(op.src_memory);
      if (!src) return Pal792BadHandle;
      return src->read(op.src_offset, op.dst_host, op.size);
    });
  }
  void submitFillMemory(amd::FillMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    auto* mem = Memory::ForTransfer(cmd.memory(), device());
    if (cmd.type() != CL_COMMAND_FILL_BUFFER) { cmd.setStatus(CL_INVALID_OPERATION); return; }
    const auto& n = cmd.size();
    if (n[1] <= 1 && n[2] <= 1) {
      finishStatus(cmd, fill(mem, cmd.origin()[0], n[0], cmd.pattern(), cmd.patternSize()));
      return;
    }
    amd::BufferRect rect;
    rect.start_ = cmd.origin()[0];
    rect.rowPitch_ = cmd.surface()[0];
    const auto surfaceRows = cmd.surface()[2];
    if (!mem || !rect.rowPitch_ || (n[2] > 1 && (surfaceRows < n[1] || surfaceRows > SIZE_MAX / rect.rowPitch_))) {
      finishStatus(cmd, Pal792BadArgument);
      return;
    }
    rect.slicePitch_ = n[2] > 1 ? surfaceRows * rect.rowPitch_ : 0;
    if (!rectFits(rect, n, mem->size())) { finishStatus(cmd, Pal792BadArgument); return; }
    for (size_t z = 0; z < n[2]; ++z) {
      for (size_t y = 0; y < n[1]; ++y) {
        const int rc = fill(mem, rect.offset(0, y, z), n[0], cmd.pattern(), cmd.patternSize());
        if (rc != Pal792Ok) { finishStatus(cmd, rc); return; }
      }
    }
  }
  void submitSvmCopyMemory(amd::SvmCopyMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    const auto bytes = cmd.srcSize();
    if (!bytes) return;
    if (!cmd.src() || !cmd.dst()) { finishStatus(cmd, Pal792BadArgument); return; }
    size_t from = 0, to = 0;
    auto* srcOwner = amd::MemObjMap::FindMemObj(cmd.src(), &from);
    auto* dstOwner = amd::MemObjMap::FindMemObj(cmd.dst(), &to);
    auto* src = srcOwner ? Memory::ForTransfer(*srcOwner, device()) : nullptr;
    auto* dst = dstOwner ? Memory::ForTransfer(*dstOwner, device()) : nullptr;
    if ((srcOwner && !src) || (dstOwner && !dst)) { finishStatus(cmd, Pal792BadHandle); return; }
    if (src && dst) finishStatus(cmd, copy(*src, *dst, from, to, bytes));
    else if (src) finishStatus(cmd, src->read(from, cmd.dst(), bytes));
    else if (dst) finishStatus(cmd, dst->write(to, cmd.src(), bytes));
    else std::memmove(cmd.dst(), cmd.src(), bytes);
  }
  void submitSvmFillMemory(amd::SvmFillMemoryCommand& cmd) override {
    if (capturing(cmd)) return;
    size_t offset = 0;
    auto* owner = amd::MemObjMap::FindMemObj(cmd.dst(), &offset);
    if (!cmd.patternSize() || cmd.times() > SIZE_MAX / cmd.patternSize()) { finishStatus(cmd, Pal792BadArgument); return; }
    finishStatus(cmd, fill(owner ? Memory::ForTransfer(*owner, device()) : nullptr, offset,
                           cmd.times()*cmd.patternSize(), cmd.pattern(), cmd.patternSize()));
  }
  void submitSvmMapMemory(amd::SvmMapMemoryCommand& cmd) override {
    // The CPU VA of a fine-grained SVM buffer is already its mapping.
    checkMap(cmd, cmd.getSvmMem(), cmd.svmPtr(), cmd.size().c[0]);
  }
  void submitSvmUnmapMemory(amd::SvmUnmapMemoryCommand& cmd) override { checkMap(cmd, cmd.getSvmMem(), cmd.svmPtr(), 1); }
  void submitSvmFreeMemory(amd::SvmFreeMemoryCommand& cmd) override {
    auto& pointers = cmd.svmPointers();
    if (auto callback = cmd.pfnFreeFunc()) callback(as_cl(cmd.queue()->asCommandQueue()), static_cast<uint32_t>(pointers.size()), pointers.data(), cmd.userData());
    else for (auto* ptr : pointers) device().svmFree(ptr);
  }
#define UNSUPPORTED(method, type) void method(amd::type& cmd) override { cmd.setStatus(CL_INVALID_OPERATION); }
  UNSUPPORTED(submitMapMemory, MapMemoryCommand)
  UNSUPPORTED(submitUnmapMemory, UnmapMemoryCommand)
  UNSUPPORTED(submitNativeFn, NativeFnCommand)
  void submitExternalSemaphoreCmd(amd::ExternalSemaphoreCmd& cmd) override {
    if (capturing(cmd)) return;
    const bool signal = cmd.semaphoreCmd() == amd::ExternalSemaphoreCmd::COMMAND_SIGNAL_EXTSEMAPHORE;
    finishStatus(cmd, SubmitExternalFence(device(), cmd.sem_ptr(), cmd.fence(), signal));
  }
  UNSUPPORTED(submitMigrateMemObjects, MigrateMemObjectsCommand)
  UNSUPPORTED(submitAcquireExtObjects, AcquireExtObjectsCommand)
  UNSUPPORTED(submitReleaseExtObjects, ReleaseExtObjectsCommand)
  UNSUPPORTED(submitPerfCounter, PerfCounterCommand)
  UNSUPPORTED(submitThreadTraceMemObjects, ThreadTraceMemObjectsCommand)
  UNSUPPORTED(submitThreadTrace, ThreadTraceCommand)
  UNSUPPORTED(submitSignal, SignalCommand)
  UNSUPPORTED(submitMakeBuffersResident, MakeBuffersResidentCommand)
  void submitSvmPrefetchAsync(amd::SvmPrefetchAsyncCommand& cmd) override {
    if (capturing(cmd)) return;
    if (!Memory::PrefetchManaged(cmd.dev_ptr(), cmd.count(), cmd.device(),
                                 cmd.cpu_access() ? amd::CpuDeviceId : cmd.numa_id()))
      cmd.setStatus(CL_INVALID_VALUE);
  }
  void SubmitSvmPrefetchBatchAsync(amd::SvmPrefetchBatchAsyncCommand& cmd) override {
    if (capturing(cmd)) return;
    const auto devices = amd::Device::getDevices(CL_DEVICE_TYPE_GPU, false);
    for (size_t i = 0; i < cmd.Count(); ++i) {
      auto* target = cmd.TargetDevices()[i];
      const auto pos = std::find(devices.begin(), devices.end(), target);
      if ((target && pos == devices.end()) || !Memory::PrefetchManaged(cmd.DevicePointers()[i], cmd.Sizes()[i],
              target, target ? static_cast<int>(pos - devices.begin()) : amd::CpuDeviceId)) {
        cmd.setStatus(CL_INVALID_VALUE);
        return;
      }
    }
  }
  void submitStreamOperation(amd::StreamOperationCommand& cmd) override {
    if (capturing(cmd)) return;
    const auto result = streamValues_.run(device(), cmd);
    if (result != CL_SUCCESS) cmd.setStatus(result);
  }
  void submitBatchMemoryOperation(amd::BatchMemoryOperationCommand& cmd) override {
    if (capturing(cmd)) return;
    const auto result = streamValues_.run(device(), cmd);
    if (result != CL_SUCCESS) cmd.setStatus(result);
  }
  void submitVirtualMap(amd::VirtualMapCommand& cmd) override {
    if (capturing(cmd)) return;
    const auto result = mapQueueVmm(device(), const_cast<void*>(cmd.ptr()), cmd.size(), cmd.memory(), cmd.trackMapping());
    if (result != CL_SUCCESS) cmd.setStatus(result);
  }
  UNSUPPORTED(submitUserEvent, UserEvent)
#undef UNSUPPORTED
 private:
  Memory* transferMemory(amd::Memory* owner) {
    return owner ? Memory::ForTransfer(*owner, device()) : nullptr;
  }
  template<class Ops, class Transfer>
  void submitLinearBatch(amd::Command& cmd, const Ops& operations, Transfer transfer) {
    if (capturing(cmd)) return;
    // Swap and indirect SDMA packets have different operands. Reject them before copying any bytes.
    for (const auto& op : operations) {
      if (op.metadata.copyOpType_ != amd::CopyMetadata::kCopyOpLinear) {
        cmd.setStatus(CL_INVALID_OPERATION);
        return;
      }
    }
    for (const auto& op : operations) {
      const int status = transfer(op);
      if (status == Pal792BadHandle) {
        cmd.setStatus(CL_INVALID_MEM_OBJECT);
        return;
      }
      if (status != Pal792Ok) {
        finishStatus(cmd, status);
        return;
      }
    }
  }
  void checkMap(amd::Command& cmd, amd::Memory* owner, const void* ptr, size_t bytes) {
    size_t offset = 0;
    auto* mem = owner ? Memory::On(*owner, device()) : nullptr;
    if (!mem || !mem->direct() || amd::MemObjMap::FindMemObj(ptr, &offset) != owner || !mem->contains(offset, bytes)) {
      cmd.setStatus(CL_INVALID_OPERATION);
      return;
    }
    MemoryBarrier();
  }
  void copy(amd::CopyMemoryCommand& cmd) {
    auto* src = Memory::ForTransfer(cmd.source(), device());
    auto* dst = Memory::ForTransfer(cmd.destination(), device());
    if (!src || !dst) { finishStatus(cmd, Pal792BadHandle); return; }
    if (cmd.type() == CL_COMMAND_COPY_BUFFER_RECT) {
      finishStatus(cmd, transferRect(cmd.srcRect(), src->size(), cmd.dstRect(), dst->size(), cmd.size(),
        [&](size_t from, size_t to, size_t bytes) { return copy(*src, *dst, from, to, bytes); }));
    } else if (cmd.type() == CL_COMMAND_COPY_IMAGE || cmd.type() == CL_COMMAND_COPY_BUFFER_TO_IMAGE ||
               cmd.type() == CL_COMMAND_COPY_IMAGE_TO_BUFFER) {
      finishStatus(cmd, copyImage(cmd, *src, *dst,
        [&](size_t from, size_t to, size_t bytes) { return copy(*src, *dst, from, to, bytes); }));
    } else if (cmd.type() == CL_COMMAND_COPY_BUFFER) {
      finishStatus(cmd, copy(*src, *dst, cmd.srcOrigin().c[0], cmd.dstOrigin().c[0], cmd.size().c[0]));
    } else {
      cmd.setStatus(CL_INVALID_OPERATION);
    }
  }
  int copy(Memory& src, Memory& dst, size_t from, size_t to, size_t bytes) {
    int status = src.copyTo(dst, from, to, bytes);
    // Only an unavailable peer path can fall back without replaying a partial submission.
    if (status != Pal792BadDevice) return status;
    return staging_.copy(from, to, bytes,
      [&](size_t pos, void* data, size_t n) { return src.read(pos, data, n) == Pal792Ok; },
      [&](size_t pos, const void* data, size_t n) { return dst.write(pos, data, n) == Pal792Ok; }) ? Pal792Ok : Pal792OperationFailed;
  }
  int fill(Memory* mem, size_t offset, size_t bytes, const void* pattern, size_t width) {
    if (!mem || !pattern || !mem->contains(offset, bytes) || !FillStaging::valid(width, bytes)) return Pal792BadArgument;
    return staging_.write(offset, bytes, pattern, width,
             [&](size_t pos, const void* data, size_t n) { return mem->write(pos, data, n) == Pal792Ok; }) ? Pal792Ok : Pal792OperationFailed;
  }
  FillStaging staging_;
  StreamValues streamValues_;
  void* hostcallBuffer_{};
};
}
amd::device::VirtualDevice* CreateQueue(amd::Device& device) { return new Queue(device); }
int PrepareQueueHostcall(amd::device::VirtualDevice* queue, uint64_t& address) {
  auto* native = dynamic_cast<Queue*>(queue);
  return native ? native->prepareHostcall(address) : Pal792BadDevice;
}
}
