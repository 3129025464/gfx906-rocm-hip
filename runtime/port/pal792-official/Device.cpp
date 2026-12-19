#include "Memory.hpp"
#include "Sampler.hpp"
#include "DeviceHeap.hpp"
#include "ExtInterop.hpp"
#include "PeerTopology.hpp"
#include <unordered_map>
#include "VirtualMemoryRaw.hpp"
#include "Win32Vmm.hpp"
#include "utils/flags.hpp"
#include "Pal792Online.hpp"
#if defined(WITH_HSA_DEVICE)
#include "../src/projects/rocr-runtime/runtime/hsa-runtime/core/inc/amd_filter_device.h"
#endif
#include "platform/context.hpp"
#include "platform/memory.hpp"
#include "device/devsignal.hpp"
#include "../src/shared/amdgpu-windows-interop/sc/HSAIL/include/amd_hsa_signal.h"
#include <windows.h>
#include <dxgi1_4.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include "Win32PageMapping.hpp"
#include <wrl/client.h>
#include <algorithm>
#include <charconv>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string_view>
#include <vector>

extern "C" NTSYSAPI BOOLEAN NTAPI RtlDllShutdownInProgress(void);

namespace Pal792Clr {
namespace {
using Microsoft::WRL::ComPtr;
#include "DeviceHeap.inc"
#include "HostcallSignal.inl"

bool readBusAddress(LUID luid, D3DKMT_ADAPTERADDRESS& address) {
  D3DKMT_OPENADAPTERFROMLUID open{};
  open.AdapterLuid = luid;
  if (D3DKMTOpenAdapterFromLuid(&open) != 0) return false;
  D3DKMT_QUERYADAPTERINFO query{};
  query.hAdapter = open.hAdapter;
  query.Type = KMTQAITYPE_ADAPTERADDRESS;
  query.pPrivateDriverData = &address;
  query.PrivateDriverDataSize = sizeof(address);
  const auto result = D3DKMTQueryAdapterInfo(&query);
  D3DKMT_CLOSEADAPTER close{};
  close.hAdapter = open.hAdapter;
  D3DKMTCloseAdapter(&close);
  return result == 0;
}
class Gfx906 final : public OnlineDevice {
 public:
  Gfx906(const std::shared_ptr<Session>& s, uint32_t index) : OnlineDevice(s, index) {}
  ~Gfx906() override {
    if (glb_ctx_) { glb_ctx_->release(); glb_ctx_ = nullptr; }
    if (context_) context_->release();
  }
  bool initialize(IDXGIFactory4& factory) {
    const auto& native = backend().devices()[ordinal()];
    const LUID luid{native.luid_low, static_cast<LONG>(native.luid_high)};
    DXGI_ADAPTER_DESC1 desc{};
    D3DKMT_ADAPTERADDRESS bus{};
    if (FAILED(factory.EnumAdapterByLuid(luid, IID_PPV_ARGS(&adapter_))) ||
        FAILED(adapter_->GetDesc1(&desc)) || desc.DeviceId != native.device_id || desc.VendorId != native.vendor_id ||
        !readBusAddress(luid, bus)) return false;
    Pal792ComputeProperties hardware{};
    auto* isa = amd::Isa::findIsa(9, 0, native.gfx_stepping, amd::Isa::Feature::Disabled, amd::Isa::Feature::Disabled);
    if (!isa || !InitializeIsa(*isa) ||
        strataPal792QueryComputeProperties(backend().handle(), ordinal(), &hardware) != Pal792Ok ||
        hardware.available_cus == 0) return false;
    if (WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, info_.boardName_, sizeof(info_.boardName_), nullptr, nullptr) == 0) return false;
    strcpy_s(info_.name_, isa->targetId());
    strcpy_s(info_.vendor_, "Advanced Micro Devices, Inc.");
    info_.vendorId_ = native.vendor_id;
    info_.pcieDeviceId_ = native.device_id;
    info_.pcieRevisionId_ = native.revision_id;
    info_.luidLowPart_ = luid.LowPart;
    info_.luidHighPart_ = luid.HighPart;
    info_.luidDeviceNodeMask_ = 1;
    info_.deviceTopology_.pcie.bus = bus.BusNumber;
    info_.deviceTopology_.pcie.device = bus.DeviceNumber;
    info_.deviceTopology_.pcie.function = bus.FunctionNumber;
    if (bus.BusNumber > 0xff || bus.DeviceNumber > 0x1f || bus.FunctionNumber > 7 ||
        std::snprintf(pciBusId_, sizeof(pciBusId_), "0000:%02x:%02x.%x",
                      unsigned(bus.BusNumber), unsigned(bus.DeviceNumber), unsigned(bus.FunctionNumber)) != 12)
      return false;
    char uuid[17]{};
    if (std::snprintf(uuid, sizeof(uuid), "%04u%04u%04u%04u", 0u, bus.BusNumber, bus.DeviceNumber, bus.FunctionNumber) != 16) return false;
    std::memcpy(info_.uuid_, uuid, sizeof(info_.uuid_));
    info_.type_ = CL_DEVICE_TYPE_GPU;
    info_.addressBits_ = 64;
    info_.maxPhysicalComputeUnits_ = info_.maxComputeUnits_ = hardware.available_cus;
    info_.maxEngineClockFrequency_ = hardware.max_engine_clock_mhz;
    info_.wavefrontWidth_ = 64;
    info_.simdPerCU_ = isa->simdPerCU();
    // Session::Open admits only gfx906. These are PAL's GfxIp9 shader-core limits.
    constexpr uint32_t wavesPerSimd = 10;
    info_.vgprAllocGranularity_ = 4;
    info_.vgprsPerSimd_ = 256;
    info_.availableVGPRs_ = info_.vgprsPerSimd_;
    info_.sgprsPerSimd_ = 800;
    info_.availableSGPRs_ = 104;
    info_.availableRegistersPerCU_ = info_.vgprsPerSimd_ * info_.simdPerCU_ * info_.wavefrontWidth_;
    info_.maxThreadsPerCU_ = info_.wavefrontWidth_ * info_.simdPerCU_ * wavesPerSimd;
    info_.localMemSize_ = info_.localMemSizePerCU_ = isa->localMemSizePerCU();
    info_.memBaseAddrAlign_ = 8 * 256; // ROCclr reports this OpenCL field in bits.
    info_.globalMemSize_ = desc.DedicatedVideoMemory;
    // GFX9 linear images. Match ROCclr PAL's row and base alignment.
    info_.imageSupport_ = true;
    info_.maxSamplers_ = 16;
    info_.maxReadImageArgs_ = 128;
    info_.maxWriteImageArgs_ = 8;
    info_.image1DMaxWidth_ = info_.image2DMaxWidth_ = info_.image2DMaxHeight_ = 16384;
    info_.image3DMaxWidth_ = info_.image3DMaxHeight_ = info_.image3DMaxDepth_ = 2048;
    info_.imageMaxArraySize_ = 8192;
    info_.imageMaxBufferSize_ = (std::min)(uint64_t(UINT32_MAX), uint64_t(desc.DedicatedVideoMemory));
    info_.imagePitchAlignment_ = info_.imageBaseAddressAlignment_ = 256;
    info_.maxMemAllocSize_ = (std::min)(static_cast<uint64_t>(desc.DedicatedVideoMemory),
      (std::max)(native.invisible_local_bytes, native.cpu_visible_local_bytes));
    info_.maxPhysicalMemAllocSize_ = amd::Os::getPhysicalMemSize();
    info_.maxWorkItemDimensions_ = 3;
    info_.maxWorkGroupSize_ = 1024;
    for (unsigned i = 0; i < 3; ++i) info_.maxWorkItemSizes_[i] = info_.maxWorkGroupSize_;
    // ROCm 10.2 publishes these PAL grid limits through both HIP device-property ABIs.
    info_.maxGridDim_[0] = (std::numeric_limits<int32_t>::max)();
    info_.maxGridDim_[1] = (std::numeric_limits<uint16_t>::max)();
    info_.maxGridDim_[2] = (std::numeric_limits<uint16_t>::max)();
    info_.svmCapabilities_ = CL_DEVICE_SVM_COARSE_GRAIN_BUFFER | CL_DEVICE_SVM_FINE_GRAIN_BUFFER | CL_DEVICE_SVM_ATOMICS;
    info_.aqlBarrierValue_ = true;  // hipDeviceAttributeCanUseStreamWaitValue, as in ROCclr PAL.
    settings_ = new amd::device::Settings;
    if (!settings_) return false;
    settings_->lcWavefrontSize64_ = true;
    settings_->customHostAllocator_ = false;
    settings_->enableExtension(ClKhrMipMapImage);
    const auto granularity = Official::GpuVaGranularity(backend().handle(), ordinal());
    info_.virtualMemoryManagement_ = granularity != 0;
    info_.virtualMemAllocGranularityMinimum_ = granularity;
    info_.virtualMemAllocGranularityRecommended_ = granularity;
    readOnlyVmm_ = granularity && Official::Win32PageMapping::supportsReadOnly(luid);
    info_.available_ = CL_TRUE;
    context_ = new amd::Context({this}, {});
    return context_ && context_->create(nullptr) == CL_SUCCESS;
  }
  std::string_view uuid() const { return {info_.uuid_, sizeof(info_.uuid_)}; }
  amd::device::Program* createProgram(amd::Program& owner, amd::option::Options*) override {
    return CreateModuleProgram(*this, owner, backend(), ordinal());
  }
  bool validateKernel(const amd::Kernel& kernel, const amd::device::VirtualDevice* queue, bool cooperative) override {
    return !cooperative && queue && &queue->device() == this && CanLaunchModuleKernel(*this, kernel);
  }
  amd::device::VirtualDevice* createVirtualDevice(amd::CommandQueue*) override { return Official::CreateQueue(*this); }
  amd::device::Memory* createMemory(amd::Memory& owner) const override { return Official::Memory::Create(*this, backend(), ordinal(), owner); }
  amd::device::Memory* createView(amd::Memory& owner, const amd::device::Memory& parent) const override {
    auto* memory = dynamic_cast<const Official::Memory*>(&parent);
    return memory ? Official::Memory::CreateView(owner, *memory) : nullptr;
  }
  void* svmAlloc(amd::Context& context, size_t bytes, size_t alignment, cl_svm_mem_flags flags, void* existing) const override {
    return Official::AllocateSvm(*this, context, bytes, alignment, flags, existing);
  }
  void svmFree(void* ptr) const override { Official::FreeSvm(ptr); }
  bool supportsManagedPrefetch() const override { return true; }
  bool SetSvmAttributes(const void* ptr, size_t bytes, amd::MemoryAdvice advice, bool cpu, int target) const override {
    return Official::Memory::AdviseManaged(ptr, bytes, advice, *this, cpu ? amd::CpuDeviceId : target);
  }
  bool GetSvmAttributes(void** out, size_t* sizes, int* attributes, size_t count,
                        const void* ptr, size_t bytes) const override {
    return Official::Memory::QueryManaged(out, sizes, attributes, count, ptr, bytes);
  }
  bool globalFreeMemory(size_t* kib) const override {
    DXGI_QUERY_VIDEO_MEMORY_INFO local{};
    if (!kib || FAILED(adapter_->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local))) return false;
    const auto available = local.Budget - (std::min)(local.Budget, local.CurrentUsage);
    kib[0] = available / 1024;
    kib[1] = (std::min)(kib[0], static_cast<size_t>(info_.maxMemAllocSize_ / 1024));
    return true;
  }
  // ROCclr uses this flag for the CPU RAM link. GPU-pair topology is queried below.
  bool isXgmi() const override { return false; }
  bool findLinkInfo(const amd::Device& other, std::vector<LinkAttrType>* attributes) override {
    const auto* peer = dynamic_cast<const Gfx906*>(&other);
    if (!attributes || !peer || peer == this || backend().handle() != peer->backend().handle()) return false;
    bool topology = false, atomics = false;
    for (const auto& attribute : *attributes) {
      switch (attribute.first) {
        case kLinkHopCount: case kLinkLinkType: topology = true; break;
        case kLinkAtomicSupport: atomics = true; break;
        default: return false;  // There is no distance result in the provider HIP API.
      }
    }
    Official::PeerLink link{};
    // A native atomic route is usable only on an admitted peer. The physical
    // topology query remains valid independently of allocation access.
    const auto peerId = as_cl(static_cast<const amd::Device*>(peer));
    const bool admitted = std::find(p2pDevices_.begin(), p2pDevices_.end(), peerId) != p2pDevices_.end();
    if ((topology || (atomics && admitted)) && !Official::ReadPeerLink(
            backend().handle(), ordinal(), peer->ordinal(), pciBusId_, peer->pciBusId_,
            topology, atomics && admitted, link)) return false;
    for (auto& [kind, value] : *attributes)
      value = kind == kLinkLinkType ? link.type : kind == kLinkHopCount ? link.hops : link.atomic;
    return true;
  }
  bool allowPeerAccess(amd::device::Memory* memory) const override {
    // Only already registered system-memory views share a backing allocation
    // across these WDDM devices. Independent VRAM allocations can reuse a VA.
    const auto* source = dynamic_cast<const Official::Memory*>(memory);
    if (!source || !source->owner() || !source->direct()) return false;
    const auto* view = Official::Memory::On(*source->owner(), *this);
    return view && view->direct() && view->sessionHandle() == backend().handle() &&
           source->sessionHandle() == view->sessionHandle() && view->ordinal() == ordinal() &&
           view->handle() && source->handle() && view->virtualAddress() == source->virtualAddress() &&
           view->size() == source->size();
  }
  bool deviceAllowAccess(void* ptr) const override {
    auto* owner = amd::MemObjMap::FindMemObj(ptr);
    return owner && Official::Memory::On(*owner, *this);
  }
  amd::device::Memory* createMemory(size_t bytes, size_t alignment) const override {
    return Official::Memory::CreatePrivate(backend(), ordinal(), bytes, alignment);
  }
  int prepareHeap(uint64_t& address) {
    std::lock_guard guard(heapMutex_);
    address = 0;
    if (!heap_buffer_) {
      constexpr uint32_t controlBytes = 128 * 1024;
      constexpr uint64_t slabBytes = 2 * 1024 * 1024;
      const uint64_t requested = InitialHeapSize();
      if (requested > UINT64_MAX - (slabBytes - 1)) return Pal792OutOfMemory;
      const uint64_t bytes = (requested + slabBytes - 1) & ~(slabBytes - 1);
      if (bytes / slabBytes > UINT32_MAX) return Pal792OutOfMemory;
      const auto slabs = static_cast<uint32_t>(bytes / slabBytes);
      std::unique_ptr<amd::device::Memory> control(createMemory(controlBytes, 0));
      if (!control) return Pal792OutOfMemory;
      std::unique_ptr<amd::device::Memory> blocks(bytes ? createMemory(bytes, slabBytes) : nullptr);
      if (bytes && !blocks) return Pal792OutOfMemory;
      const auto controlAddress = control->virtualAddress();
      const uint64_t blocksAddress = blocks ? blocks->virtualAddress() : 0;
      const Pal792KernelArg args[] = {{&controlAddress, sizeof(controlAddress)}, {&blocksAddress, sizeof(blocksAddress)},
                                     {&controlBytes, sizeof(controlBytes)}, {&slabs, sizeof(slabs)}};
      Pal792ModuleApi api{};
      Pal792Program program = 0;
      Pal792Function function = 0;
      const auto session = backend().handle();
      int status = strataPal792GetModuleInterface(1, sizeof(api), &api);
      if (status == Pal792Ok) status = api.load(session, ordinal(), heapShader, sizeof(heapShader), &program);
      if (status == Pal792Ok) status = api.function(session, program, "gfx906_init_heap", &function);
      if (status == Pal792Ok) status = api.launch_1d(session, function, 256, 256, args, 4);
      if (program) {
        const int unloaded = api.unload(session, program);
        if (status == Pal792Ok) status = unloaded;
      }
      if (status != Pal792Ok) return status;
      initial_heap_buffer_ = blocks.release();
      heap_buffer_ = control.release();
    }
    address = heap_buffer_->virtualAddress();
    return Pal792Ok;
  }
  amd::device::Signal* createSignal() const override { return new (std::nothrow) HostcallSignal; }
  bool createSampler(const amd::Sampler& owner, amd::device::Sampler** out) const override {
    return Official::Sampler::Create(owner, backend(), ordinal(), out);
  }
  VmmExportStatus ExportShareableVMMHandle(amd::Memory& owner, int flags, void* out,
                                            amd::Memory::HandleType type) override {
    return flags == 0 && type == amd::Memory::kHandleWin32 &&
        Official::ExportWin32VmmPhysical(owner, static_cast<void**>(out)) ?
        VmmExportStatus::kSuccess : VmmExportStatus::kError;
  }
  amd::Memory* ImportShareableVMMHandle(void* handle, amd::Memory::HandleType type) override {
    return type == amd::Memory::kHandleWin32 ? Official::ImportWin32VmmPhysical(*this, handle) : nullptr;
  }
  bool getVmmAllocInfo(amd::Memory& owner, VmmLocationType* location, int* id, size_t* bytes) const override {
    if (!(owner.getMemFlags() & ROCCLR_MEM_PHYMEM) || !location || !id || !bytes ||
        !Official::Memory::On(owner, *this)) return false;
    *location = VmmLocationType::kDevice;
    *id = index();
    *bytes = owner.getSize();
    return true;
  }
  bool bindExternalDevice(uint, void* const[], void*, bool) override { return false; }
  bool unbindExternalDevice(uint, void* const[], void*, bool) override { return false; }
  bool amdFileRead(amd::Os::FileDesc, void*, uint64_t, int64_t, uint64_t*, int32_t*) override { return false; }
  bool amdFileWrite(amd::Os::FileDesc, void*, uint64_t, int64_t, uint64_t*, int32_t*) override { return false; }
  bool importExtSemaphore(void** out, const amd::Os::FileDesc& handle, amd::ExternalSemaphoreHandleType type) override {
    using Type = amd::ExternalSemaphoreHandleType;
    const bool timeline = type == Type::D3D12Fence || type == Type::D3D11Fence || type == Type::TimelineSemaphoreWin32;
    const bool ntHandle = type != Type::OpaqueWin32Kmt;
    if (!out || !handle || (!timeline && type != Type::OpaqueWin32 && type != Type::OpaqueWin32Kmt)) return false;
    auto sem = Official::OpenExternalSemaphore(backend().handle(), ordinal(), handle, ntHandle, timeline);
    if (!sem) return false;
    std::lock_guard lock(semaphoresMutex_);
    const auto key = sem.get();
    try {
      semaphores_.emplace(key, std::move(sem));
    } catch (const std::bad_alloc&) {
      return false;
    }
    *out = key;
    return true;
  }
  void DestroyExtSemaphore(void* handle) override {
    std::lock_guard lock(semaphoresMutex_);
    semaphores_.erase(handle);
  }
  int externalFence(const void* handle, uint64_t value, bool signal) {
    std::shared_ptr<Official::ExternalSemaphore> sem;
    {
      std::lock_guard lock(semaphoresMutex_);
      const auto it = semaphores_.find(handle);
      if (it == semaphores_.end()) return Pal792BadHandle;
      sem = it->second;
    }
    return Official::RunExternalFence(sem, value, signal);
  }
  cl_int queryWin32Sharing() const {
    std::lock_guard lock(shareProbeMutex_);
    if (win32Sharing_) return CL_SUCCESS;
    const auto bytes = info_.virtualMemAllocGranularityMinimum_;
    if (!bytes) return CL_INVALID_OPERATION;
    amd::Memory* physical = nullptr;
    auto rc = Official::CreateWin32VmmPhysical(context(), bytes, nullptr, physical);
    if (rc != CL_SUCCESS) return rc;
    void* handle = nullptr;
    if (Official::ExportWin32VmmPhysical(*physical, &handle)) {
      auto* imported = Official::ImportWin32VmmPhysical(*this, handle);
      CloseHandle(handle);
      if (imported) { imported->release(); win32Sharing_ = true; }
    }
    physical->release();
    return win32Sharing_ ? CL_SUCCESS : CL_INVALID_OPERATION;
  }
  bool readOnlyVmm() const { return readOnlyVmm_; }
#include "VirtualMemoryDevice.inl"
 private:
  bool readOnlyVmm_{};
  mutable std::mutex shareProbeMutex_;
  mutable bool win32Sharing_{};
  std::mutex semaphoresMutex_;
  std::unordered_map<const void*, std::shared_ptr<Official::ExternalSemaphore>> semaphores_;
  std::mutex heapMutex_;
  ComPtr<IDXGIAdapter3> adapter_;
  char pciBusId_[16]{};
};
std::vector<size_t> deviceOrder(std::string_view visible, const std::vector<std::unique_ptr<Gfx906>>& cards) {
  std::vector<size_t> order;
  if (visible.empty()) {
    for (size_t i = 0; i < cards.size(); ++i) order.push_back(i);
    return order;
  }
  while (!visible.empty()) {
    const auto comma = visible.find(',');
    const auto token = visible.substr(0, comma);
    size_t index = cards.size();
    if (token.starts_with("GPU-")) {
      auto found = std::find_if(cards.begin(), cards.end(), [&](const auto& card) { return card->uuid() == token.substr(4); });
      index = size_t(found - cards.begin());
    } else {
      const auto end = token.data() + token.size();
      const auto parsed = std::from_chars(token.data(), end, index);
      if (parsed.ec != std::errc{} || parsed.ptr != end) break;
    }
    if (index >= cards.size() || std::find(order.begin(), order.end(), index) != order.end()) break;
    order.push_back(index);
    if (comma == visible.npos) break;
    visible.remove_prefix(comma + 1);
  }
  return order;
}
}

bool Official::UsesPalWin32Vmm(const amd::Device& device) {
  return dynamic_cast<const Gfx906*>(&device) != nullptr;
}

cl_int Official::QueryWin32VmmSharing(const amd::Device& device) {
  auto* card = dynamic_cast<const Gfx906*>(&device);
  return card ? card->queryWin32Sharing() : CL_INVALID_OPERATION;
}

bool Official::SupportsWin32ReadOnlyVmm(const amd::Device& device) {
  auto* card = dynamic_cast<const Gfx906*>(&device);
  return card && card->readOnlyVmm();
}

int Official::SubmitExternalFence(const amd::Device& device, const void* handle, uint64_t value, bool signal) {
  auto* card = dynamic_cast<Gfx906*>(const_cast<amd::Device*>(&device));
  return card ? card->externalFence(handle, value, signal) : Pal792BadDevice;
}

int Official::PrepareDeviceHeap(const amd::Device& device, uint64_t& address) {
  auto* card = dynamic_cast<Gfx906*>(const_cast<amd::Device*>(&device));
  return card ? card->prepareHeap(address) : Pal792BadDevice;
}

bool RegisterOnlineDevices(const char* visible) {
  std::shared_ptr<Session> session;
  const int status = Session::Open(strataPal792GetResourceInterface, session);
  if (status != Pal792Ok) { LogPrintfError("Could not open WDDM PAL resources (%d)", status); return false; }
  ComPtr<IDXGIFactory4> factory;
  if (FAILED(CreateDXGIFactory1(IID_PPV_ARGS(&factory)))) return false;
  std::vector<std::unique_ptr<Gfx906>> cards;
  for (uint32_t i = 0; i < session->devices().size(); ++i) {
    auto card = std::make_unique<Gfx906>(session, i);
    if (!card->initialize(*factory.Get())) return false;
    cards.push_back(std::move(card));
  }
#if defined(WITH_HSA_DEVICE)
  // ROCr first filters physical adapters. HIP ordinals below are relative to
  // that result, including when automatic selection uses the PAL backend.
  if (const char* mask = std::getenv("ROCR_VISIBLE_DEVICES")) {
    std::vector<std::string> uuids;
    for (const auto& card : cards) {
      uuids.push_back("GPU-" + std::string(card->uuid()));
    }
    std::vector<std::unique_ptr<Gfx906>> filtered;
    for (size_t i : rocr::AMD::RvdFilter::SelectFromDeviceUuids(mask, std::move(uuids))) {
      filtered.push_back(std::move(cards[i]));
    }
    cards = std::move(filtered);
  }
#endif
  const auto order = deviceOrder(visible ? visible : "", cards);
  for (size_t source : order) {
    auto& reader = *cards[source];
    for (size_t destination : order) {
      if (source == destination) continue;
      auto& owner = *cards[destination];
      bool readable = false, writable = false;
      if (Official::ReadPeerAccess(session->handle(), reader.ordinal(), owner.ordinal(), readable, writable) &&
          readable && writable) {
        reader.p2pDevices_.push_back(as_cl(static_cast<amd::Device*>(&owner)));
        owner.p2p_access_devices_.push_back(&reader);
      }
    }
  }
  for (size_t i : order) {
    std::unique_ptr<OnlineDevice> card = std::move(cards[i]);
    if (!OnlineDevice::Publish(card)) return false;
  }
  return true;
}
}
