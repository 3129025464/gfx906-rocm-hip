#include "Pal792Registration.hpp"
#ifdef STRATA_PAL792_NATIVE_HOST
#include "Pal792Host.h"
#endif
#include "Pal792Online.hpp"
#include "Pal792Fill.hpp"
#ifdef STRATA_PAL792_ROCCLR_MODULES
#include "OnlineModules.hpp"
#endif
#include "platform/command.hpp"
#include "platform/context.hpp"
#include "platform/memory.hpp"
#include <windows.h>
#include <dxgi1_4.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <limits>
#include <mutex>
#include <string_view>
#include <utility>

namespace Pal792Clr {
namespace {
using Microsoft::WRL::ComPtr;

#ifdef STRATA_PAL792_NATIVE_HOST
// Other adapters reserve the first adapter's SVM VA. Keep the owner until their mappings are gone.
struct SharedHostRoot {
  explicit SharedHostRoot(const Session& session) : session(session) {}
  ~SharedHostRoot() {
    if (buffer && session.operations().release(session.handle(), buffer) != Pal792Ok)
      LogError("PAL 792 shared host memory release failed");
  }
  const Session& session;
  Pal792Buffer buffer = 0;
};
#endif

class Allocation final : public amd::device::Memory {
 public:
  Allocation(amd::Memory& owner, const Session& session) : Memory(owner), session_(session) {}
  ~Allocation() override {
#ifdef STRATA_PAL792_NATIVE_HOST
    if (root_ && root_->buffer == buffer_) return;
#endif
    if (buffer_) {
      const int status = session_.operations().release(session_.handle(), buffer_);
      if (status != Pal792Ok) LogPrintfError("PAL 792 release failed (%d)", status);
    }
  }
#ifdef STRATA_PAL792_ROCCLR_MODULES
  void AdoptGlobal(const Pal792GlobalView& view) {
    buffer_ = view.buffer;
    gpu_va_ = view.gpu_address;
    resource_offset_ = view.offset;
  }
#endif
  bool Allocate(uint32_t ordinal) {
    return session_.operations().allocate(session_.handle(), ordinal, size(), &buffer_, &gpu_va_) == Pal792Ok;
  }
#ifdef STRATA_PAL792_NATIVE_HOST
  bool AllocateHost(uint32_t gpu, const Allocation* existing, bool svm_atomics) {
    root_ = existing ? existing->root_ : std::make_shared<SharedHostRoot>(session_);
    if (!root_ || Pal792CreateHostMemory(session_.handle(), gpu, size(), root_->buffer, svm_atomics,
                                         &buffer_, &gpu_va_) != Pal792Ok) return false;
    if (!existing) root_->buffer = buffer_;
    host_ = reinterpret_cast<unsigned char*>(gpu_va_);
    flags_ |= HostMemoryDirectAccess;
    return true;
  }
  bool PinHost(uint32_t gpu, void* ptr) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const uint64_t page = system.dwPageSize;
    const uintptr_t raw = reinterpret_cast<uintptr_t>(ptr);
    if (!raw || !page || (page & (page - 1)) || size() > UINTPTR_MAX - raw) return false;
    const uintptr_t base = raw & ~(page - 1);
    const uint64_t span = raw - base + size();
    if (span > UINT64_MAX - (page - 1)) return false;
    const uint64_t rounded = (span + page - 1) & ~(page - 1);
    if (Pal792RegisterHostPages(session_.handle(), gpu, reinterpret_cast<void*>(base), rounded,
                                &buffer_, &gpu_va_) != Pal792Ok) return false;
    resource_offset_ = raw - base;
    gpu_va_ += resource_offset_;
    host_ = static_cast<unsigned char*>(ptr);
    flags_ |= HostMemoryDirectAccess | HostMemoryRegistered;
    return true;
  }
  unsigned char* hostPointer() const { return host_; }
#endif
  int CopyTo(const Allocation& target, size_t from, size_t to, size_t bytes) const {
    if (&session_ != &target.session_) return Pal792BadHandle;
    return strataPal792CopyDeviceBuffers(session_.handle(), buffer_, resource_offset_ + from,
                                         target.buffer_, target.resource_offset_ + to, bytes);
  }
  uint64_t resourceOffset() const { return resource_offset_; }
  Pal792Buffer resourceBuffer() const { return buffer_; }
  uint64_t virtualAddress() const override { return gpu_va_; }
  uint64_t originalDeviceAddress() const override { return gpu_va_; }
  bool pinSystemMemory(void*, size_t) override { return false; }
  bool Read(size_t offset, void* output, size_t bytes) const {
#ifdef STRATA_PAL792_NATIVE_HOST
    if (host_) {
      if (offset > size() || bytes > size() - offset || !output) return false;
      MemoryBarrier();
      std::memmove(output, host_ + offset, bytes);
      return true;
    }
#endif
    return offset <= size() && bytes <= size() - offset &&
           session_.operations().read(session_.handle(), buffer_, resource_offset_ + offset, output, bytes) == Pal792Ok;
  }
  bool Write(size_t offset, const void* input, size_t bytes) const {
#ifdef STRATA_PAL792_NATIVE_HOST
    if (host_) {
      if (offset > size() || bytes > size() - offset || !input) return false;
      std::memmove(host_ + offset, input, bytes);
      MemoryBarrier();
      return true;
    }
#endif
    return offset <= size() && bytes <= size() - offset &&
           session_.operations().write(session_.handle(), buffer_, resource_offset_ + offset, input, bytes) == Pal792Ok;
  }
 private:
  const Session& session_;
  Pal792Buffer buffer_ = 0;
#ifdef STRATA_PAL792_NATIVE_HOST
  std::shared_ptr<SharedHostRoot> root_;
  unsigned char* host_ = nullptr;
#endif
  uint64_t resource_offset_ = 0;
  uint64_t gpu_va_ = 0;
};

class TransferQueue final : public amd::device::VirtualDevice {
 public:
  explicit TransferQueue(amd::Device& device) : VirtualDevice(device) {}
  uint64_t getQueueID() override { return reinterpret_cast<uintptr_t>(this); }
  bool isFenceDirty() const override { return false; }
  void HiddenHeapInit() override {}
  bool dispatchAqlPacketBatch(const std::vector<uint8_t*>&, const std::vector<std::string>&,
                              amd::AccumulateCommand*) override { return false; }
  void submitReadMemory(amd::ReadMemoryCommand& cmd) override {
    auto* allocation = Get(cmd.source());
    if (cmd.type() != CL_COMMAND_READ_BUFFER || !allocation ||
        !allocation->Read(cmd.origin().c[0], cmd.destination(), cmd.size().c[0])) Error(cmd);
  }
  void submitWriteMemory(amd::WriteMemoryCommand& cmd) override {
    auto* allocation = Get(cmd.destination());
    if (cmd.type() != CL_COMMAND_WRITE_BUFFER || !allocation ||
        !allocation->Write(cmd.origin().c[0], cmd.source(), cmd.size().c[0])) Error(cmd);
  }
  void submitCopyMemory(amd::CopyMemoryCommand& cmd) override {
    if (cmd.type() == CL_COMMAND_COPY_BUFFER) Copy(cmd);
    else Unsupported(cmd);
  }
  void submitCopyMemoryP2P(amd::CopyMemoryP2PCommand& cmd) override { Copy(cmd); }
 private:
  FillStaging fillStaging_;
 public:
  void submitFillMemory(amd::FillMemoryCommand& cmd) override {
    auto* target = Get(cmd.memory());
    const size_t width = cmd.patternSize(), bytes = cmd.size().c[0], offset = cmd.origin().c[0];
    if (!target || cmd.type() != CL_COMMAND_FILL_BUFFER || !FillStaging::valid(width, bytes) ||
        offset > target->size() || bytes > target->size() - offset) {
      Unsupported(cmd);
      return;
    }
    if (!fillStaging_.write(offset, bytes, cmd.pattern(), width,
                            [target](size_t pos, const void* data, size_t n) { return target->Write(pos, data, n); }))
      Error(cmd);
  }
  void submitMarker(amd::Marker&) override {}
  void flush(amd::Command* cmd, bool) override {
    // All the resource API reads and writes have completed by the time their submit returns.
    while (cmd) {
      auto* next = cmd->getNext();
      if (cmd->status() == CL_SUBMITTED) cmd->setStatus(CL_RUNNING);
      if (cmd->status() == CL_RUNNING) cmd->setStatus(CL_COMPLETE);
      cmd->release();
      cmd = next;
    }
  }
#define PAL792_UNSUPPORTED_COMMAND(Method, Type) void Method(amd::Type& cmd) override { Unsupported(cmd); }
  PAL792_UNSUPPORTED_COMMAND(submitMapMemory, MapMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitUnmapMemory, UnmapMemoryCommand)
#ifdef STRATA_PAL792_ROCCLR_MODULES
  void submitKernel(amd::NDRangeKernelCommand& cmd) override { SubmitModuleKernel(device(), cmd); }
#else
  PAL792_UNSUPPORTED_COMMAND(submitKernel, NDRangeKernelCommand)
#endif
  PAL792_UNSUPPORTED_COMMAND(submitNativeFn, NativeFnCommand)
  PAL792_UNSUPPORTED_COMMAND(submitAccumulate, AccumulateCommand)
  PAL792_UNSUPPORTED_COMMAND(submitExternalSemaphoreCmd, ExternalSemaphoreCmd)
  PAL792_UNSUPPORTED_COMMAND(submitMigrateMemObjects, MigrateMemObjectsCommand)
  PAL792_UNSUPPORTED_COMMAND(submitAcquireExtObjects, AcquireExtObjectsCommand)
  PAL792_UNSUPPORTED_COMMAND(submitReleaseExtObjects, ReleaseExtObjectsCommand)
  PAL792_UNSUPPORTED_COMMAND(submitPerfCounter, PerfCounterCommand)
  PAL792_UNSUPPORTED_COMMAND(submitThreadTraceMemObjects, ThreadTraceMemObjectsCommand)
  PAL792_UNSUPPORTED_COMMAND(submitThreadTrace, ThreadTraceCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmFreeMemory, SvmFreeMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmCopyMemory, SvmCopyMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmFillMemory, SvmFillMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmMapMemory, SvmMapMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmUnmapMemory, SvmUnmapMemoryCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSignal, SignalCommand)
  PAL792_UNSUPPORTED_COMMAND(submitMakeBuffersResident, MakeBuffersResidentCommand)
  PAL792_UNSUPPORTED_COMMAND(submitSvmPrefetchAsync, SvmPrefetchAsyncCommand)
  PAL792_UNSUPPORTED_COMMAND(submitStreamOperation, StreamOperationCommand)
  PAL792_UNSUPPORTED_COMMAND(submitBatchMemoryOperation, BatchMemoryOperationCommand)
  PAL792_UNSUPPORTED_COMMAND(submitVirtualMap, VirtualMapCommand)
  PAL792_UNSUPPORTED_COMMAND(submitUserEvent, UserEvent)
#undef PAL792_UNSUPPORTED_COMMAND
 private:
  static void Error(amd::Command& cmd) { cmd.setStatus(CL_OUT_OF_RESOURCES); }
  static void Unsupported(amd::Command& cmd) { cmd.setStatus(CL_INVALID_OPERATION); }
  static Allocation* Get(amd::Memory& owner) {
    auto* device = owner.GetDeviceById();
    return device ? dynamic_cast<Allocation*>(owner.getDeviceMemory(*device, false)) : nullptr;
  }
  void Copy(amd::CopyMemoryCommand& cmd) {
    auto* source = Get(cmd.source());
    auto* target = Get(cmd.destination());
    size_t from = cmd.srcOrigin().c[0], to = cmd.dstOrigin().c[0], remaining = cmd.size().c[0];
    if (!source || !target || from > source->size() || to > target->size() ||
        remaining > source->size()-from || remaining > target->size()-to) { Error(cmd); return; }
#ifdef STRATA_PAL792_NATIVE_HOST
    if (source->hostPointer()) {
      MemoryBarrier();
      if (!target->Write(to, source->hostPointer() + from, remaining)) Error(cmd);
      return;
    }
    if (target->hostPointer()) {
      if (!source->Read(from, target->hostPointer() + to, remaining)) Error(cmd);
      MemoryBarrier();
      return;
    }
#endif
    const auto engine = cmd.copyMetadata().copyEnginePreference_;
    if (engine == amd::CopyMetadata::NONE || engine == amd::CopyMetadata::BLIT) {
      const int status = source->CopyTo(*target, from, to, remaining);
      if (status != Pal792BadDevice) {
        if (status == Pal792BadArgument) Unsupported(cmd);
        else if (status != Pal792Ok) Error(cmd);
        return;
      }
    } else if (source->resourceBuffer() == target->resourceBuffer()) {
      const auto input = source->resourceOffset() + from, output = target->resourceOffset() + to;
      if (input == output) return;
      if (remaining > (input < output ? output - input : input - output)) { Unsupported(cmd); return; }
    }
    // Preserve a bounded fallback if a peer mapping is unavailable or DMA was explicitly requested.
    if (!fillStaging_.copy(from, to, remaining,
            [source](size_t pos, void* data, size_t bytes) { return source->Read(pos, data, bytes); },
            [target](size_t pos, const void* data, size_t bytes) { return target->Write(pos, data, bytes); }))
      Error(cmd);

  }
};

class HardwareDevice final : public OnlineDevice {
 public:
  HardwareDevice(std::shared_ptr<Session> session, uint32_t ordinal) : OnlineDevice(std::move(session), ordinal) {}
  ~HardwareDevice() override { if (context_) context_->release(); }
  bool Initialize(IDXGIFactory4* factory) {
    const auto& native = backend().devices()[ordinal()];
    const LUID luid{native.luid_low, static_cast<LONG>(native.luid_high)};
    if (FAILED(factory->EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter_)))) return false;
    DXGI_ADAPTER_DESC1 desc{};
    if (FAILED(adapter_->GetDesc1(&desc)) || desc.VendorId != native.vendor_id || desc.DeviceId != native.device_id) return false;
    auto* isa = amd::Isa::findIsa(9, 0, native.gfx_stepping, amd::Isa::Feature::Disabled, amd::Isa::Feature::Disabled);
    if (!isa || !InitializeIsa(*isa)) return false;
    if (!WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, info_.boardName_, sizeof(info_.boardName_), nullptr, nullptr)) return false;
    strcpy_s(info_.name_, isa->targetId());
    strcpy_s(info_.vendor_, "Advanced Micro Devices, Inc.");
    info_.type_ = CL_DEVICE_TYPE_GPU;
    info_.vendorId_ = native.vendor_id;
    info_.pcieDeviceId_ = native.device_id;
    info_.pcieRevisionId_ = native.revision_id;
    Pal792ComputeProperties compute{};
    if (strataPal792QueryComputeProperties(backend().handle(), ordinal(), &compute) != Pal792Ok) return false;
    info_.maxComputeUnits_ = compute.available_cus;
    // Match the upstream gfx906 PAL backend's CU mask and scheduling limit.
    info_.maxPhysicalComputeUnits_ = compute.available_cus;
    info_.maxEngineClockFrequency_ = compute.max_engine_clock_mhz;
    info_.luidLowPart_ = native.luid_low;
    info_.luidHighPart_ = native.luid_high;
    info_.luidDeviceNodeMask_ = 1;
    info_.globalMemSize_ = desc.DedicatedVideoMemory;
    info_.maxMemAllocSize_ = (std::min)(static_cast<uint64_t>(desc.DedicatedVideoMemory),
        (std::max)(native.cpu_visible_local_bytes, native.invisible_local_bytes));
    info_.maxPhysicalMemAllocSize_ = amd::Os::getPhysicalMemSize();
    info_.addressBits_ = sizeof(void*) * 8;
    info_.memBaseAddrAlign_ = 256 * 8;
    info_.wavefrontWidth_ = 64;
#ifdef STRATA_PAL792_ROCCLR_MODULES
    info_.maxWorkItemDimensions_ = 3;
    info_.maxWorkGroupSize_ = 1024;
    info_.maxWorkItemSizes_[0] = info_.maxWorkGroupSize_;
    info_.maxWorkItemSizes_[1] = info_.maxWorkGroupSize_;
    info_.maxWorkItemSizes_[2] = info_.maxWorkGroupSize_;
    info_.localMemSize_ = isa->localMemSizePerCU();
#endif
    info_.simdPerCU_ = isa->simdPerCU();
    info_.localMemSizePerCU_ = isa->localMemSizePerCU();
    info_.svmCapabilities_ = CL_DEVICE_SVM_COARSE_GRAIN_BUFFER;
#ifdef STRATA_PAL792_NATIVE_HOST
    // The upstream PAL HIP backend uses SVM_ATOMICS for host-context allocation selection.
    // Host-native PCIe atomic support is a separate device attribute.
    info_.svmCapabilities_ |= CL_DEVICE_SVM_FINE_GRAIN_BUFFER | CL_DEVICE_SVM_ATOMICS;
#endif
    if (!ReadPciAddress(luid)) return false;
    settings_ = new amd::device::Settings();
    if (!settings_) return false;
    settings_->lcWavefrontSize64_ = 1;
    settings_->customHostAllocator_ = 0;
    info_.available_ = CL_TRUE;
    context_ = new amd::Context({this}, {});
    return context_ && context_->create(nullptr) == CL_SUCCESS;
  }
  amd::device::VirtualDevice* createVirtualDevice(amd::CommandQueue*) override { return new TransferQueue(*this); }
  amd::device::Memory* createMemory(amd::Memory& owner) const override {
#ifdef STRATA_PAL792_NATIVE_HOST
    if (owner.getType() == CL_MEM_OBJECT_BUFFER && !owner.parent()) {
      auto host = std::make_unique<Allocation>(owner, backend());
      if (owner.getMemFlags() & CL_MEM_USE_HOST_PTR)
        return host->PinHost(ordinal(), owner.getHostMem()) ? host.release() : nullptr;
      if (owner.getMemFlags() & CL_MEM_SVM_FINE_GRAIN_BUFFER) {
        const auto* first = owner.getContext().devices().front();
        auto* root = first == this ? nullptr : dynamic_cast<Allocation*>(owner.getDeviceMemory(*first, false));
        const bool svm_atomics = (owner.getMemFlags() & CL_MEM_SVM_ATOMICS) != 0;
        if ((first != this && !root) || !host->AllocateHost(ordinal(), root, svm_atomics)) return nullptr;
        if (first == this) owner.setSvmPtr(host->hostPointer());
        return host.release();
      }
    }
#endif
    if (owner.getType() != CL_MEM_OBJECT_BUFFER || owner.parent() || owner.getContext().devices().size() != 1 ||
        owner.getSvmPtr() != reinterpret_cast<void*>(1)) return nullptr;
    auto buffer = std::make_unique<Allocation>(owner, backend());
    if (!buffer->Allocate(ordinal())) return nullptr;
    owner.setSvmPtr(reinterpret_cast<void*>(buffer->virtualAddress()));
    return buffer.release();
  }
  void* svmAlloc(amd::Context& ctx, size_t size, size_t alignment, cl_svm_mem_flags flags, void* ptr) const override {
    if (!size || alignment > 65536) return nullptr;
#ifdef STRATA_PAL792_NATIVE_HOST
    if (flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) {
      if (flags & ~(CL_MEM_SVM_FINE_GRAIN_BUFFER | CL_MEM_SVM_ATOMICS)) return nullptr;
      if (ptr) {
        auto* existing = amd::MemObjMap::FindMemObj(ptr);
        return existing && existing->getSvmPtr() == ptr && &existing->getContext() == &ctx &&
            existing->getDeviceMemory(*this, false) ? ptr : nullptr;
      }
    } else
#endif
    if (ptr || flags || ctx.devices().size() != 1 || ctx.devices().front() != this) return nullptr;
    auto* buffer = new (ctx) amd::Buffer(ctx, flags, size, reinterpret_cast<void*>(1));
    if (!buffer) return nullptr;
    if (!buffer->create(nullptr, false, false, true)) { buffer->release(); return nullptr; }
    std::lock_guard<std::mutex> lock(address_mutex_);
    void* va = buffer->getSvmPtr();
    if (!va || amd::MemObjMap::FindMemObj(va) || amd::MemObjMap::FindMemObj(static_cast<char*>(va)+size-1)) {
      LogPrintfError("PAL 792 GPU %u could not register address %p (%zu bytes)", ordinal(), va, size);
      buffer->release(); return nullptr;
    }
    amd::MemObjMap::AddMemObj(va, buffer);
    return va;
  }
  void svmFree(void* ptr) const override {
    std::lock_guard<std::mutex> lock(address_mutex_);
    auto* buffer = amd::MemObjMap::FindMemObj(ptr);
    if (buffer && buffer->getSvmPtr() == ptr) { amd::MemObjMap::RemoveMemObj(ptr); buffer->release(); }
  }
  bool globalFreeMemory(size_t* free_kib) const override {
    DXGI_QUERY_VIDEO_MEMORY_INFO info{};
    if (!free_kib || FAILED(adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return false;
    const auto avail = info.Budget - (std::min)(info.Budget,info.CurrentUsage);
    free_kib[0] = static_cast<size_t>(avail / 1024);
    free_kib[1] = (std::min)(free_kib[0], static_cast<size_t>(info_.maxMemAllocSize_ / 1024));
    return true;
  }
#ifdef STRATA_PAL792_ROCCLR_MODULES
  amd::device::Program* createProgram(amd::Program& owner, amd::option::Options*) override {
    return CreateModuleProgram(*this, owner, backend(), ordinal());
  }
#else
  amd::device::Program* createProgram(amd::Program&, amd::option::Options*) override { return nullptr; }
#endif
  amd::device::Memory* createMemory(size_t, size_t) const override { return nullptr; }
  amd::device::Memory* createView(amd::Memory&, const amd::device::Memory&) const override { return nullptr; }
  bool createSampler(const amd::Sampler&, amd::device::Sampler**) const override { return false; }
  amd::device::Signal* createSignal() const override { return nullptr; }
#if defined(__clang__)
#if __has_feature(address_sanitizer)
  amd::device::UriLocator* createUriLocator() const override { return nullptr; }
#endif
#endif
  bool bindExternalDevice(uint, void* const[], void*, bool) override { return false; }
  bool unbindExternalDevice(uint, void* const[], void*, bool) override { return false; }
  bool amdFileRead(amd::Os::FileDesc, void*, uint64_t, int64_t, uint64_t*, int32_t*) override { return false; }
  bool amdFileWrite(amd::Os::FileDesc, void*, uint64_t, int64_t, uint64_t*, int32_t*) override { return false; }
  bool importExtSemaphore(void**, const amd::Os::FileDesc&, amd::ExternalSemaphoreHandleType) override { return false; }
  void DestroyExtSemaphore(void*) override {}
  void* virtualAlloc(void*, size_t, size_t) override { return nullptr; }
  bool virtualFree(void*) override { return false; }
  bool SetMemAccess(void*, size_t, VmmAccess, VmmLocationType) override { return false; }
  bool GetMemAccess(void*, VmmAccess*) const override { return false; }
  bool ValidateMemAccess(amd::Memory&, bool) const override { return false; }
#ifdef STRATA_PAL792_ROCCLR_MODULES
  bool validateKernel(const amd::Kernel& kernel, const amd::device::VirtualDevice* queue, bool cooperative) override {
    return queue && &queue->device() == this && !cooperative && CanLaunchModuleKernel(*this, kernel);
  }
#else
  bool validateKernel(const amd::Kernel&, const amd::device::VirtualDevice*, bool) override { return false; }
#endif
  bool isXgmi() const override { return false; }
  bool deviceAllowAccess(void*) const override { return false; }
  bool allowPeerAccess(amd::device::Memory*) const override { return false; }
  bool MatchesUuid(std::string_view id) const { return id == std::string_view(info_.uuid_, sizeof(info_.uuid_)); }
 private:
  bool ReadPciAddress(LUID luid) {
    D3DKMT_OPENADAPTERFROMLUID open{}; open.AdapterLuid = luid;
    if (D3DKMTOpenAdapterFromLuid(&open) != 0) return false;
    D3DKMT_ADAPTERADDRESS address{};
    D3DKMT_QUERYADAPTERINFO query{}; query.hAdapter = open.hAdapter; query.Type = KMTQAITYPE_ADAPTERADDRESS;
    query.pPrivateDriverData = &address; query.PrivateDriverDataSize = sizeof(address);
    const auto result = D3DKMTQueryAdapterInfo(&query);
    D3DKMT_CLOSEADAPTER close{}; close.hAdapter = open.hAdapter; D3DKMTCloseAdapter(&close);
    if (result != 0) return false;
    info_.deviceTopology_.pcie.bus = address.BusNumber;
    info_.deviceTopology_.pcie.device = address.DeviceNumber;
    info_.deviceTopology_.pcie.function = address.FunctionNumber;
    char uuid[17]{};
    if (std::snprintf(uuid, sizeof(uuid), "%04u%04u%04u%04u", 0u, address.BusNumber, address.DeviceNumber, address.FunctionNumber) != 16) return false;
    std::memcpy(info_.uuid_, uuid, sizeof(info_.uuid_));
    return true;
  }
  inline static std::mutex address_mutex_;
  ComPtr<IDXGIAdapter3> adapter_;
};
}  // namespace

#ifdef STRATA_PAL792_ROCCLR_MODULES
amd::Memory* WrapGlobal(const amd::Device& device, const Session& session, const Pal792GlobalView& view) {
  // The GPU instructions refer directly to these bytes in the relocated code object.
  // Give ROCclr a bounded view with the same device address and the retained PAL backing.
  auto& context = device.context();
  auto* buffer = new (context) amd::Buffer(context, ROCCLR_MEM_INTERNAL_MEMORY,
                                           static_cast<size_t>(view.bytes), reinterpret_cast<void*>(view.gpu_address));
  if (!buffer) return nullptr;
  if (!buffer->create(nullptr, false, true)) { buffer->release(); return nullptr; }
  auto* memory = new Allocation(*buffer, session);
  if (!memory) { buffer->release(); return nullptr; }
  memory->AdoptGlobal(view);
  buffer->replaceDeviceMemory(&device, memory);
  buffer->getUserData().deviceId = device.index();
  return buffer;
}

bool ResolveKernelBuffer(const amd::Device& device, amd::Memory& owner, uintptr_t pointer, Pal792KernelArg& arg) {
  auto* allocation = dynamic_cast<Allocation*>(owner.getDeviceMemory(device, false));
  if (!allocation) return false;
  size_t offset = 0;
  if (amd::MemObjMap::FindMemObj(reinterpret_cast<void*>(pointer), &offset) != &owner) return false;
  const size_t bytes = (std::min)(owner.getSize(), allocation->size());
  if (offset >= bytes) return false;
  arg.buffer = allocation->resourceBuffer();
  arg.offset = allocation->resourceOffset() + offset;
  arg.span = bytes - offset;
  return arg.buffer != 0;
}
#endif

bool RegisterOnlineDevices(const char* visible) {
  std::shared_ptr<Session> session;
  const int status = Session::Open(strataPal792GetResourceInterface, session);
  if (status != Pal792Ok) { LogPrintfError("PAL 792 resource session open failed (%d)", status); return false; }
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
  std::vector<std::unique_ptr<HardwareDevice>> available;
  for (uint32_t i = 0; i < session->devices().size(); ++i) {
    auto device = std::make_unique<HardwareDevice>(session, i);
    if (!device->Initialize(factory.Get())) return false;
    available.push_back(std::move(device));
  }
  std::vector<size_t> order;
  std::string_view list(visible ? visible : "");
  if (list.empty()) {
    for (size_t i = 0; i < available.size(); ++i) order.push_back(i);
  } else while (!list.empty()) {
    const auto comma = list.find(',');
    const auto item = list.substr(0, comma);
    size_t index = available.size();
    if (item.starts_with("GPU-")) {
      for (size_t i = 0; i < available.size(); ++i) if (available[i]->MatchesUuid(item.substr(4))) { index = i; break; }
    } else {
      const auto end = item.data() + item.size();
      const auto parsed = std::from_chars(item.data(), end, index);
      if (parsed.ec != std::errc{} || parsed.ptr != end) break;
    }
    if (index >= available.size() || std::find(order.begin(), order.end(), index) != order.end()) break;
    order.push_back(index);
    if (comma == std::string_view::npos) break;
    list.remove_prefix(comma+1);
  }
  for (const size_t i : order) {
    std::unique_ptr<OnlineDevice> ready = std::move(available[i]);
    if (!OnlineDevice::Publish(ready)) return false;
  }
  return !order.empty();
}
}  // namespace Pal792Clr
