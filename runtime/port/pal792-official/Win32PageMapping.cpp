#include <cstdint>
#include <new>
#include <cstdio>
#include <vector>
#include "Win32PageMapping.hpp"

namespace Pal792Clr::Official {
bool Win32PageMapping::supportsReadOnly(LUID luid) {
  D3DKMT_OPENADAPTERFROMLUID adapter{};
  adapter.AdapterLuid = luid;
  if (D3DKMTOpenAdapterFromLuid(&adapter) < 0) return false;
  D3DKMT_QUERY_GPUMMU_CAPS caps{};
  D3DKMT_QUERYADAPTERINFO query{};
  query.hAdapter = adapter.hAdapter;
  query.Type = KMTQAITYPE_QUERY_GPUMMU_CAPS;
  query.pPrivateDriverData = &caps;
  query.PrivateDriverDataSize = sizeof(caps);
  const NTSTATUS status = D3DKMTQueryAdapterInfo(&query);
  D3DKMT_CLOSEADAPTER close{adapter.hAdapter};
  D3DKMTCloseAdapter(&close);
  return status >= 0 && caps.Caps.Flags.ReadOnlyMemorySupported;
}

bool Win32PageMapping::openQueue(LUID luid) {
  D3DKMT_OPENADAPTERFROMLUID adapter{};
  adapter.AdapterLuid = luid;
  if (D3DKMTOpenAdapterFromLuid(&adapter) < 0) return false;
  adapter_ = adapter.hAdapter;
  D3DKMT_CREATEDEVICE device{};
  device.hAdapter = adapter_;
  if (D3DKMTCreateDevice(&device) < 0) return false;
  device_ = device.hDevice;
  D3DKMT_CREATEPAGINGQUEUE queue{};
  queue.hDevice = device_;
  queue.Priority = D3DDDI_PAGINGQUEUE_PRIORITY_NORMAL;
  if (D3DKMTCreatePagingQueue(&queue) < 0) return false;
  queue_ = queue.hPagingQueue;
  fence_ = queue.hSyncObject;

  return true;
}

bool Win32PageMapping::reserveZero(LUID luid, size_t bytes) {
  if (!bytes || !openQueue(luid)) { std::fprintf(stderr, "Sparse WDDM paging queue unavailable\n"); return false; }
  D3DDDI_RESERVEGPUVIRTUALADDRESS request{};
  request.hAdapter = adapter_;
  request.Size = bytes;
  // Modern WDDM reserves VA first. Zero is a page mapping protection.
  const auto status = D3DKMTReserveGpuVirtualAddress(&request);
  if (status != 0 || !request.VirtualAddress || request.VirtualAddress % 65536) {
    std::fprintf(stderr, "Sparse WDDM reservation status=%08lx address=%llx size=%zu luid=%lx:%lx\n",
        static_cast<unsigned long>(status), request.VirtualAddress, bytes, static_cast<unsigned long>(luid.HighPart), luid.LowPart);
    if (status != 0) return false;
  }
  reserved_ = request.VirtualAddress;
  reservedBytes_ = bytes;
  return reserved_ && !(reserved_ % 65536) && unbind(reserved_, bytes);
}

bool Win32PageMapping::unbind(uint64_t address, size_t bytes) {
  if (!bytes || !reserved_ || address < reserved_ || bytes > reservedBytes_ ||
      address - reserved_ > reservedBytes_ - bytes || ((address | bytes) % 65536)) return false;
  D3DDDI_MAPGPUVIRTUALADDRESS request{};
  request.hPagingQueue = queue_;
  request.BaseAddress = address;
  request.SizeInPages = bytes / 4096;
  request.Protection.Zero = 1;
  NTSTATUS status = D3DKMTMapGpuVirtualAddress(&request);
  const bool ok = waitPaging(status, request.PagingFenceValue) && request.VirtualAddress == address;
  if (!ok) std::fprintf(stderr, "Sparse WDDM zero remap status=%08lx\n", static_cast<unsigned long>(status));
  return ok;
}

bool Win32PageMapping::open(LUID luid, HANDLE shared) try {
  if (!openQueue(luid)) return false;
  D3DKMT_QUERYRESOURCEINFOFROMNTHANDLE sizes{};
  sizes.hDevice = device_;
  sizes.hNtHandle = shared;
  if (D3DKMTQueryResourceInfoFromNtHandle(&sizes) < 0 || sizes.NumAllocations != 1) return false;
  std::vector<unsigned char> runtime(sizes.PrivateRuntimeDataSize);
  std::vector<unsigned char> driver(sizes.TotalPrivateDriverDataSize);
  std::vector<unsigned char> resourceData(sizes.ResourcePrivateDriverDataSize);
  D3DDDI_OPENALLOCATIONINFO2 info{};
  D3DKMT_OPENRESOURCEFROMNTHANDLE resource{};
  resource.hDevice = device_;
  resource.hNtHandle = shared;
  resource.NumAllocations = 1;
  resource.pOpenAllocationInfo2 = &info;
  resource.PrivateRuntimeDataSize = sizes.PrivateRuntimeDataSize;
  resource.pPrivateRuntimeData = runtime.data();
  resource.TotalPrivateDriverDataBufferSize = sizes.TotalPrivateDriverDataSize;
  resource.pTotalPrivateDriverDataBuffer = driver.data();
  resource.ResourcePrivateDriverDataSize = sizes.ResourcePrivateDriverDataSize;
  resource.pResourcePrivateDriverData = resourceData.data();
  if (D3DKMTOpenResourceFromNtHandle(&resource) < 0) return false;
  resource_ = resource.hResource;
  allocation_ = info.hAllocation;
  if (!resource_ || !allocation_) return false;
  D3DDDI_MAKERESIDENT resident{};
  resident.hPagingQueue = queue_;
  resident.NumAllocations = 1;
  resident.AllocationList = &allocation_;
  const NTSTATUS status = D3DKMTMakeResident(&resident);
  resident_ = status >= 0 && resident.NumAllocations == 1;
  return resident_ && waitPaging(status, resident.PagingFenceValue);
} catch (const std::bad_alloc&) {
  return false;
}

bool Win32PageMapping::map(uint64_t address, size_t bytes, bool writable, size_t offset) {
  // WDDM measures offsets and lengths in 4 KiB pages even for a 64 KiB
  // allocation. The caller already validated the entire reserved VA range.
  constexpr uint64_t page = 4096;
  if (!address || !bytes || ((address | offset | bytes) % page) || !allocation_) return false;
  D3DDDI_MAPGPUVIRTUALADDRESS map{};
  map.hPagingQueue = queue_;
  map.hAllocation = allocation_;
  map.BaseAddress = address;
  map.SizeInPages = bytes / page;
  map.OffsetInPages = offset / page;
  map.Protection.Write = writable;
  const NTSTATUS status = D3DKMTMapGpuVirtualAddress(&map);
  return waitPaging(status, map.PagingFenceValue) && map.VirtualAddress == address;
}

bool Win32PageMapping::waitPaging(NTSTATUS status, uint64_t fenceValue) const {
  if (status == 0x103 /* STATUS_PENDING */) {
    D3DKMT_WAITFORSYNCHRONIZATIONOBJECTFROMCPU wait{};
    wait.hDevice = device_;
    wait.ObjectCount = 1;
    wait.ObjectHandleArray = &fence_;
    wait.FenceValueArray = &fenceValue;
    status = D3DKMTWaitForSynchronizationObjectFromCpu(&wait);
  }
  return status == 0;
}

Win32PageMapping::~Win32PageMapping() {
  if (reserved_) {
    D3DKMT_FREEGPUVIRTUALADDRESS free{};
    free.hAdapter = adapter_;
    free.BaseAddress = reserved_;
    free.Size = reservedBytes_;
    D3DKMTFreeGpuVirtualAddress(&free);
  }
  if (resident_) {
    D3DKMT_EVICT evict{};
    evict.hDevice = device_;
    evict.NumAllocations = 1;
    evict.AllocationList = &allocation_;
    D3DKMTEvict(&evict);
  }
  if (resource_) {
    D3DKMT_DESTROYALLOCATION2 release{};
    release.hDevice = device_;
    release.hResource = resource_;
    D3DKMTDestroyAllocation2(&release);
  }
  if (queue_) {
    D3DDDI_DESTROYPAGINGQUEUE destroy{queue_};
    D3DKMTDestroyPagingQueue(&destroy);
  }
  if (device_) {
    D3DKMT_DESTROYDEVICE destroy{device_};
    D3DKMTDestroyDevice(&destroy);
  }
  if (adapter_) {
    D3DKMT_CLOSEADAPTER close{adapter_};
    D3DKMTCloseAdapter(&close);
  }
}
}
