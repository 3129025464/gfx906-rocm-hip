#include "Memory.hpp"
#include "Host.hpp"
#include "device/devhostcall.hpp"
#include "VirtualMemoryRaw.hpp"
#include "Win32Vmm.hpp"
#include "Win32PageMapping.hpp"
#include "Win32SharedImage.hpp"
#include "Win32ImageDescriptors.hpp"
#include "ExtInterop.hpp"
#include "platform/context.hpp"
#include "platform/external_memory.hpp"
#include "platform/memory.hpp"
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>
#include <atomic>
#include <cstring>
#include <mutex>

extern "C" NTSYSAPI BOOLEAN NTAPI RtlDllShutdownInProgress(void);

namespace Pal792Clr::Official {
namespace {
std::mutex svmRegistry;
HostOptions hostOptions(cl_mem_flags flags, size_t contextDevices) {
  constexpr cl_mem_flags pairFlags = CL_MEM_SVM_FINE_GRAIN_BUFFER | CL_MEM_SVM_ATOMICS | ROCCLR_MEM_INTERPROCESS;
  // NUMA policies and other allocation-specific flags require a fresh native allocation.
  const bool eligible = contextDevices == 2 && (flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) && !(flags & ~pairFlags);
  return {(flags & CL_MEM_SVM_ATOMICS) != 0, (flags & ROCCLR_MEM_INTERPROCESS) != 0, eligible};
}
}
std::mutex& vmmMutex() { static std::mutex mutex; return mutex; }
bool Memory::Record::reserveAdapterVa(uint64_t address, uint64_t size) {
  const auto& gpu = session.devices()[ordinal];
  D3DKMT_OPENADAPTERFROMLUID open{};
  open.AdapterLuid.LowPart = gpu.luid_low;
  open.AdapterLuid.HighPart = static_cast<LONG>(gpu.luid_high);
  if (D3DKMTOpenAdapterFromLuid(&open) < 0) return false;
  D3DDDI_RESERVEGPUVIRTUALADDRESS request{};
  request.hAdapter = open.hAdapter;
  request.BaseAddress = address;
  request.Size = size;
  request.ReservationType = D3DDDIGPUVIRTUALADDRESS_RESERVE_NO_ACCESS;
  const NTSTATUS result = D3DKMTReserveGpuVirtualAddress(&request);
  if (result < 0) {
    D3DKMT_CLOSEADAPTER close{open.hAdapter};
    D3DKMTCloseAdapter(&close);
    LogPrintfError("WDDM adapter %u could not reserve VA %p, status 0x%08x", ordinal,
                   reinterpret_cast<void*>(address), static_cast<unsigned>(result));
    return false;
  }
  vaAdapter = open.hAdapter;
  vaBase = request.VirtualAddress;
  vaSize = size;
  return vaBase == address;
}
Memory::Record::~Record() {
  if (vaAdapter && !RtlDllShutdownInProgress()) {
    D3DKMT_FREEGPUVIRTUALADDRESS range{};
    range.hAdapter = vaAdapter;
    range.BaseAddress = vaBase;
    range.Size = vaSize;
    const NTSTATUS status = D3DKMTFreeGpuVirtualAddress(&range);
    if (status < 0) LogPrintfError("WDDM adapter %u VA release failed: 0x%08x", ordinal, static_cast<unsigned>(status));
    D3DKMT_CLOSEADAPTER close{vaAdapter};
    D3DKMTCloseAdapter(&close);
  }
  if (id) {
    const int status = session.operations().release(session.handle(), id);
    if (status != Pal792Ok) LogPrintfError("PAL 792 release failed (%d)", status);
  }
}
Memory* Memory::On(amd::Memory& owner, const amd::Device& device) {
  return dynamic_cast<Memory*>(owner.getDeviceMemory(device, false));
}
Memory* Memory::ForTransfer(amd::Memory& owner, const amd::Device& queueDevice) {
  if (auto* local = On(owner, queueDevice)) return local;
  auto* original = owner.GetDeviceById();
  return original ? On(owner, *original) : nullptr;
}
Memory* Memory::Create(const amd::Device& dev, const Session& session, uint32_t ordinal, amd::Memory& owner) {
  if (auto* image = owner.asImage()) {
    auto* parent = owner.parent();
    if (parent && parent->isInterop()) return CreateSharedImage(*image, session, ordinal, nullptr);
    auto* local = parent ? On(*parent, dev) : nullptr;
    if (parent && !local) return nullptr;
    return CreateImage(*image, session, ordinal, local);
  }
  if (owner.getType() != CL_MEM_OBJECT_BUFFER || !owner.getSize()) return nullptr;
  if (auto* parent = owner.parent()) {
    auto* mem = On(*parent, dev);
    return mem ? CreateView(owner, *mem) : nullptr;
  }
  auto record = std::make_shared<Record>(session);
  record->ordinal = ordinal;
  std::unique_ptr<Memory> result(new Memory(owner, record));
  if (!result) return nullptr;
  const auto flags = owner.getMemFlags();
  auto& address = result->address_;
  auto* external = owner.isInterop() ? owner.getInteropObj()->asExternalMemory() : nullptr;
  if (external && IsWin32VmmPhysical(owner)) {
    // For HIP's own shareable allocations the NT handle and WDDM allocation
    // already identify the same pages. Bind them directly in PAL's VA range.
    const auto alignment = dev.info().virtualMemAllocGranularityMinimum_;
    if (!alignment || owner.getSize() % alignment) return nullptr;
    if (ReserveGpuVa(session.handle(), ordinal, owner.getSize(), alignment, 0, 0,
                     &record->id, &address) != Pal792Ok ||
        !MapWin32VmmPhysical(owner, dev, address, owner.getSize(), true)) return nullptr;
    owner.setSvmPtr(reinterpret_cast<void*>(address));
  } else if (external) {
    using Type = amd::ExternalMemory::HandleType;
    bool ntHandle;
    switch (external->Type()) {
      case Type::OpaqueWin32: case Type::D3D12Heap: case Type::D3D12Resource: case Type::D3D11Resource:
        ntHandle = true;
        break;
      case Type::OpaqueWin32Kmt: case Type::D3D11ResourceKmt:
        ntHandle = false;
        break;
      default:
        return nullptr;
    }
    if (ImportExternalBuffer(session.handle(), ordinal, external->Handle(), ntHandle, owner.getSize(),
                             &record->id, &address) != Pal792Ok) return nullptr;
    if ((flags & ROCCLR_MEM_PHYMEM) ||
        ((flags & ROCCLR_MEM_INTERPROCESS) && owner.getContext().devices()[0] == &dev))
      owner.setSvmPtr(reinterpret_cast<void*>(address));
  } else if (flags & CL_MEM_VA_RANGE_AMD) {
    auto* first = owner.numDevices() ? dynamic_cast<Memory*>(owner.svmBase()) : nullptr;
    if (first) record->root = first->record_->root ? first->record_->root : first->record_;
    const auto minimum = dev.info().virtualMemAllocGranularityMinimum_;
    const auto alignment = (std::max)(size_t(minimum), owner.getAlignment());
    const auto requested = reinterpret_cast<uintptr_t>(owner.getSvmPtr());
    if (!minimum) return nullptr;
    auto status = ReserveGpuVa(session.handle(), ordinal, owner.getSize(), alignment,
                               record->root ? record->root->id : 0, requested, &record->id, &address);
    if (status != Pal792Ok && requested && !first)
      status = ReserveGpuVa(session.handle(), ordinal, owner.getSize(), alignment, 0, 0, &record->id, &address);
    if (status != Pal792Ok) return nullptr;
    // PAL's secondary object borrows the address but WDDM still needs a real
    // no-access reservation on this adapter before its paging queue can remap it.
    if (first && !record->reserveAdapterVa(address, owner.getSize())) return nullptr;
    if (!first) owner.setSvmPtr(reinterpret_cast<void*>(address));
  } else if (flags & CL_MEM_USE_HOST_PTR) {
    SYSTEM_INFO system{};
    GetSystemInfo(&system);
    const size_t page = system.dwPageSize;
    const auto ptr = reinterpret_cast<uintptr_t>(owner.getHostMem());
    if (!ptr || !page || (page & (page - 1)) || owner.getSize() > UINTPTR_MAX - ptr) return nullptr;
    const auto head = ptr % page;
    const auto span = head + owner.getSize();
    if (span > SIZE_MAX - (page - 1)) return nullptr;
    const auto size = (span + page - 1) & ~(page - 1);
    if (RegisterHost(session.handle(), ordinal, reinterpret_cast<void*>(ptr - head), size,
                     &record->id, &address) != Pal792Ok) return nullptr;
    result->offset_ = head;
    address += head;
    result->host_ = reinterpret_cast<unsigned char*>(ptr);
    result->flags_ |= HostMemoryDirectAccess | HostMemoryRegistered;
  } else if (flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) {
    const auto svm = reinterpret_cast<uintptr_t>(owner.getSvmPtr());
    if (svm != 1) {
      auto* base = dynamic_cast<Memory*>(owner.svmBase());
      if (!svm || !base || !base->direct() || base->address_ != svm) return nullptr;
      record->root = base->record_->root ? base->record_->root : base->record_;
    }
    const auto options = hostOptions(flags, owner.getContext().devices().size());
    if (AllocateHost(session.handle(), ordinal, owner.getSize(), record->root ? record->root->id : 0,
                     options, &record->id, &address) != Pal792Ok) return nullptr;
    result->host_ = reinterpret_cast<unsigned char*>(address);
    result->flags_ |= HostMemoryDirectAccess;
    if (!record->root) owner.setSvmPtr(result->host_);
  } else if (!owner.getSvmPtr() && flags == CL_MEM_READ_WRITE && amd::IsHostcallDevMem()) {
    if (owner.getContext().devices().size() != 1) return nullptr;
    std::unique_ptr<Memory> backing(CreatePrivate(session, ordinal, owner.getSize(), owner.getAlignment()));
    if (!backing) return nullptr;
    result->record_ = std::move(backing->record_);
    address = backing->address_;
    result->offset_ = backing->offset_;
  } else {
    if (owner.getSvmPtr() != reinterpret_cast<void*>(1) || owner.getContext().devices().size() != 1) return nullptr;
    if (session.operations().allocate(session.handle(), ordinal, owner.getSize(), &record->id, &address) != Pal792Ok) return nullptr;
    owner.setSvmPtr(reinterpret_cast<void*>(address));
  }
  return result.release();
}
Memory* Memory::CreatePrivate(const Session& session, uint32_t ordinal, size_t bytes, size_t alignment) {
  if (!bytes || (alignment && (alignment & (alignment - 1)))) return nullptr;
  // The raw PAL device allocator guarantees 64 KiB alignment. Keep the full allocation
  // alive when a caller (e.g. a device heap) requires a more tightly aligned subrange.
  constexpr size_t nativeAlignment = 64 * 1024;
  const size_t extra = alignment > nativeAlignment ? alignment - nativeAlignment : 0;
  if (bytes > SIZE_MAX - extra) return nullptr;
  auto record = std::make_shared<Record>(session);
  record->ordinal = ordinal;
  uint64_t base = 0;
  if (session.operations().allocate(session.handle(), ordinal, bytes + extra, &record->id, &base) != Pal792Ok)
    return nullptr;
  const size_t offset = alignment ? ((0 - base) & (alignment - 1)) : 0;
  if (!base || offset > extra || base > UINT64_MAX - offset) return nullptr;
  auto* memory = new (std::nothrow) Memory(bytes, std::move(record));
  if (memory) {
    memory->address_ = base + offset;
    memory->offset_ = offset;
  }
  return memory;
}
Memory* Memory::CreateView(amd::Memory& owner, const Memory& parent) {
  if (auto* image = owner.asImage())
    return CreateImage(*image, parent.record_->session, parent.ordinal(), &parent);
  const auto origin = owner.getOrigin();
  if (!parent.contains(origin, owner.getSize())) return nullptr;
  auto* view = new Memory(owner, parent.record_);
  if (view) {
    view->offset_ = parent.offset_ + origin;
    view->address_ = parent.address_ + origin;
    view->host_ = parent.direct() ? parent.host_ + origin : nullptr;
    view->flags_ = parent.flags_.load();
  }
  return view;
}
// A sparse image owns one zero-backed GPU VA reservation. Each bound tile
// retains its physical allocation independently of the caller's HIP handle.
struct SparseImageState {
  std::vector<amd::Memory*> tiles;
  std::mutex lock;
  std::unique_ptr<Win32PageMapping> range;
  ~SparseImageState() {
    range.reset();
    for (auto* allocation : tiles) if (allocation) allocation->release();
  }
};
cl_int BindSparseTile(amd::Image& owner, const amd::Device& device, size_t tile,
                      amd::Memory* backing, size_t offset) {
  auto* image = Memory::On(owner, device);
  auto* layout = image ? image->imageLayout() : nullptr;
  if (!layout || !layout->sparse) return CL_INVALID_OPERATION;
  auto& sparse = *layout->sparse;
  std::lock_guard guard(sparse.lock);
  if (tile >= sparse.tiles.size() || offset % SparseTileBytes) return CL_INVALID_VALUE;
  auto*& old = sparse.tiles[tile];
  if ((old != nullptr) == (backing != nullptr)) return CL_INVALID_VALUE;
  const auto va = sparse.range->address() + tile * SparseTileBytes;
  if (backing) {
    if (!IsWin32VmmPhysical(*backing)) return CL_INVALID_OPERATION;
    if (offset > backing->getSize() || SparseTileBytes > backing->getSize() - offset) return CL_INVALID_VALUE;
    if (!MapWin32VmmPhysical(*backing, device, va, SparseTileBytes, true, offset)) return CL_OUT_OF_RESOURCES;
    backing->retain();
  } else {
    if (!sparse.range->unbind(va, SparseTileBytes)) return CL_OUT_OF_RESOURCES;
    old->release();
  }
  old = backing;
  return CL_SUCCESS;
}
Memory* Memory::CreateImage(amd::Image& owner, const Session& session, uint32_t ordinal, const Memory* parent) {
  if (parent && parent->image_ && parent->image_->sparse) return nullptr;
  if (parent && parent->image_ && parent->image_->shared)
    return CreateSharedImage(owner, session, ordinal, parent);
  // Foreign textures can be tiled or compressed. Only plain buffers and our linear images have a known layout.
  if (owner.isInterop() || (parent && parent->owner() && parent->owner()->isInterop())) return nullptr;
  auto layout = std::make_unique<LinearImage>();
  const auto inheritedPitch = parent ? (parent->image_ ? parent->image_->rowPitch : owner.getRowPitch()) : 0;
  if (!layout->describe(owner, inheritedPitch)) return nullptr;
  std::shared_ptr<Record> record = parent ? parent->record_ : std::make_shared<Record>(session);
  auto result = std::unique_ptr<Memory>(new Memory(owner, record));
  auto& address = result->address_;
  if (parent) {
    size_t offset = owner.getOrigin();
    if (parent->image_ && parent->image_->levels > 1) {
      size_t levelOffset{};
      if (offset || !layout->bind(owner, parent->address_) ||
          !layout->selectLevel(owner, *parent->image_, levelOffset)) return nullptr;
      offset = levelOffset;
    } else if (owner.getBaseMipLevel()) return nullptr;
    if (!parent->contains(offset, layout->lastByte)) return nullptr;
    result->offset_ = parent->offset_ + offset;
    result->size_ = (std::min)(layout->bytes, parent->size() - offset);
    address = parent->address_ + offset;
    result->host_ = parent->direct() ? parent->host_ + offset : nullptr;
    result->flags_ = parent->flags_.load();
  } else {
    record->ordinal = ordinal;
    result->size_ = layout->bytes;
    if (owner.getMemFlags() & Win32SparseImage) {
      auto state = std::make_shared<SparseImageState>();
      state->range = std::make_unique<Win32PageMapping>();
      state->tiles.resize(layout->bytes / SparseTileBytes, nullptr);
      const auto& gpu = session.devices()[ordinal];
      LUID luid{gpu.luid_low, static_cast<LONG>(gpu.luid_high)};
      if (!state->range->reserveZero(luid, layout->bytes)) return nullptr;
      address = state->range->address();
      layout->sparse = std::move(state);
    } else if (session.operations().allocate(session.handle(), ordinal, layout->bytes, &record->id, &address) != Pal792Ok)
      return nullptr;
  }
  if ((!parent || !parent->image_ || parent->image_->levels == 1) && !layout->bind(owner, address)) return nullptr;
  owner.setBytePitch(layout->rowPitch);
  result->image_ = std::move(layout);
  return result.release();
}
Memory* Memory::CreateSharedImage(amd::Image& owner, const Session& session, uint32_t ordinal, const Memory* parent) {
  auto layout = std::make_unique<LinearImage>();
  layout->shared = std::make_unique<SharedImageView>();
  const unsigned count = (std::max)(owner.getMipLevels(), 1u);
  unsigned first = owner.getBaseMipLevel();
  if (parent) {
    const auto& original = *parent->image_;
    if (first >= original.shared->levelCount || count > original.shared->levelCount - first) return nullptr;
    first += original.baseLevel;
    layout->levels = original.levels;
    layout->shared->transfers = original.shared->transfers;
    layout->shared->views = original.shared->views;
  } else {
    auto* buffer = owner.parent();
    auto* resource = buffer && buffer->isInterop() ? buffer->getInteropObj()->asExternalMemory() : nullptr;
    if (!resource || resource->Type() != amd::ExternalMemory::HandleType::D3D12Resource) return nullptr;
    const auto& gpu = session.devices()[ordinal];
    if (Win32SharedImage::Open(gpu.luid_low, gpu.luid_high, resource->Handle(), layout->shared->transfers) != CL_SUCCESS ||
        Win32ImageDescriptors::Open(gpu.luid_low, gpu.luid_high, resource->Handle(),
            static_cast<unsigned>(owner.getWidth()), static_cast<unsigned>(owner.getHeight()),
            count, layout->shared->views) != CL_SUCCESS) return nullptr;
    layout->levels = count;
  }
  if (!layout->describeShared(owner, first, count)) return nullptr;
  auto record = parent ? parent->record_ : std::make_shared<Record>(session);
  if (!parent) record->ordinal = ordinal;
  auto result = std::unique_ptr<Memory>(new Memory(owner, std::move(record)));
  result->address_ = layout->shared->views->address();
  result->image_ = std::move(layout);
  return result.release();
}
const void* GetWin32SurfaceSrd(const amd::device::Memory& memory) {
  auto* local = dynamic_cast<const Memory*>(&memory);
  const auto* layout = local ? local->imageLayout() : nullptr;
  if (layout && layout->sparse) return nullptr;
  if (!layout || !layout->shared) return memory.cpuSrd();
  return layout->shared->surfaceAvailable ? layout->shared->surface.data() : nullptr;
}
Memory* Memory::AdoptGlobal(amd::Memory& owner, const Session& session, const Pal792GlobalView& desc) {
  auto* view = new Memory(owner, std::make_shared<Record>(session));
  if (view) {
    view->record_->id = desc.buffer;
    view->address_ = desc.gpu_address;
    view->offset_ = desc.offset;
  }
  return view;
}
int Memory::read(size_t offset, void* dst, size_t bytes) const {
  if (!contains(offset, bytes) || (bytes && !dst)) return Pal792BadArgument;
  if (!bytes) return Pal792Ok;
  if (isVaRange() && GetAccess() == kMemAccessNone)
    return Pal792BadArgument;
  if (host_) {
    MemoryBarrier();
    std::memmove(dst, host_ + offset, bytes);
    return Pal792Ok;
  }
  const auto& session = record_->session;
  return session.operations().read(session.handle(), handle(), offset_ + offset, dst, bytes);
}
int Memory::write(size_t offset, const void* src, size_t bytes) const {
  if (!contains(offset, bytes) || (bytes && !src)) return Pal792BadArgument;
  if (!bytes) return Pal792Ok;
  if (isVaRange() && GetAccess() != kMemAccessReadWrite)
    return Pal792BadArgument;
  if (host_) {
    std::memmove(host_ + offset, src, bytes);
    MemoryBarrier();
    return Pal792Ok;
  }
  const auto& session = record_->session;
  return session.operations().write(session.handle(), handle(), offset_ + offset, src, bytes);
}
int Memory::copyTo(Memory& dst, size_t from, size_t to, size_t bytes) const {
  if (&record_->session != &dst.record_->session || !contains(from, bytes) || !dst.contains(to, bytes)) return Pal792BadArgument;
  if (!bytes) return Pal792Ok;
  if ((isVaRange() && GetAccess() == kMemAccessNone) ||
      (dst.isVaRange() && dst.GetAccess() != kMemAccessReadWrite))
    return Pal792BadArgument;
  if (host_) {
    MemoryBarrier();
    return dst.write(to, host_ + from, bytes);
  }
  if (dst.host_) {
    const int status = read(from, dst.host_ + to, bytes);
    MemoryBarrier();
    return status;
  }
  return strataPal792CopyDeviceBuffers(record_->session.handle(), handle(), offset_ + from, dst.handle(), dst.offset_ + to, bytes);
}

void* AllocateSvm(const amd::Device& device, amd::Context& context, size_t bytes, size_t alignment,
                  cl_svm_mem_flags flags, void* existing) {
  if (!bytes || alignment > 4096 || (alignment && (alignment & (alignment - 1)))) return nullptr;
  if (existing) {
    auto* owner = amd::MemObjMap::FindMemObj(existing);
    return owner && &owner->getContext() == &context && owner->getSvmPtr() == existing && Memory::On(*owner, device) ? existing : nullptr;
  }
  // Mirrors pal::Device::svmAlloc's hidden amd::Buffer and per-adapter views.
  // The coarse VRAM path exposes no cross-process handle in this WDDM backend.
  if ((flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) && amd::IS_HIP && PAL_HIP_IPC_FLAG) flags |= ROCCLR_MEM_INTERPROCESS;
  auto* owner = new (context) amd::Buffer(context, flags, bytes, reinterpret_cast<void*>(1));
  if (!owner) return nullptr;
  if (!owner->create(nullptr, false, false, true)) { owner->release(); return nullptr; }
  const auto address = reinterpret_cast<uintptr_t>(owner->getSvmPtr());
  std::lock_guard lock(svmRegistry);
  if (address <= 1 || bytes - 1 > UINTPTR_MAX - address || amd::MemObjMap::FindMemObj(owner->getSvmPtr()) ||
      amd::MemObjMap::FindMemObj(reinterpret_cast<void*>(address + bytes - 1))) { owner->release(); return nullptr; }
  if (!device.registerSvmAllocation(*owner)) { owner->release(); return nullptr; }
  return owner->getSvmPtr();
}
#include "VirtualMemoryQueue.inl"

void FreeSvm(void* address) {
  std::lock_guard lock(svmRegistry);
  auto* owner = amd::MemObjMap::FindMemObj(address);
  if (owner && owner->getSvmPtr() == address) { amd::MemObjMap::RemoveMemObj(address); owner->release(); }
}
}

namespace Pal792Clr {
amd::Memory* WrapGlobal(const amd::Device& dev, const Session& session, const Pal792GlobalView& desc) {
  auto& context = dev.context();
  auto* owner = new (context) amd::Buffer(context, ROCCLR_MEM_INTERNAL_MEMORY, desc.bytes, reinterpret_cast<void*>(desc.gpu_address));
  if (!owner) return nullptr;
  auto* memory = owner->create(nullptr, false, true) ? Official::Memory::AdoptGlobal(*owner, session, desc) : nullptr;
  if (!memory) { owner->release(); return nullptr; }
  owner->replaceDeviceMemory(&dev, memory);
  owner->getUserData().deviceId = dev.index();
  return owner;
}
bool ResolveKernelBuffer(const amd::Device& dev, amd::Memory& owner, uintptr_t address, Pal792KernelArg& arg) {
  auto* memory = Official::Memory::On(owner, dev);
  if (!owner.ValidateMemAccess(dev, false)) return false;
  size_t offset = 0;
  if (!memory || amd::MemObjMap::FindMemObj(reinterpret_cast<void*>(address), &offset, &dev) != &owner || offset >= memory->size()) return false;
  arg.buffer = memory->handle();
  arg.offset = memory->offset() + offset;
  arg.span = memory->size() - offset;
  return arg.buffer != 0;
}
}
