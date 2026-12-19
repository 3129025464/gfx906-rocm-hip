#include "Win32Vmm.hpp"
#include "Win32PageMapping.hpp"
#include "Memory.hpp"
#include "platform/external_memory.hpp"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <optional>

namespace Pal792Clr::Official {
namespace {
using Microsoft::WRL::ComPtr;

LUID deviceLuid(const amd::Device& dev) {
  return {dev.info().luidLowPart_, static_cast<LONG>(dev.info().luidHighPart_)};
}

// A physical allocation keeps its own NT reference even if the exporting process
// or the caller closes its copy. PAL owns the compute view of the same resource.
class SharedBuffer final : public amd::Buffer, public amd::ExternalMemory {
 public:
  SharedBuffer(amd::Context& context, size_t bytes, HANDLE handle, const Win32PoolBufferId* pool)
      : Buffer(context, pool ? (ROCCLR_MEM_INTERPROCESS | CL_MEM_READ_WRITE) : ROCCLR_MEM_PHYMEM, bytes),
        ExternalMemory(handle, nullptr, amd::ExternalMemory::HandleType::D3D12Resource) {
    setInteropObj(this);
    if (pool) poolId_ = *pool;
  }
  ~SharedBuffer() override { CloseHandle(Handle()); }
  const Win32PoolBufferId* poolId() const { return poolId_ ? &*poolId_ : nullptr; }
  bool map(const amd::Device& dev, uint64_t address, size_t bytes, bool writable, size_t offset) {
    if (getContext().devices()[0] != &dev || offset > getSize() || bytes > getSize() - offset) return false;
    // Memory::create establishes this queue before publishing the allocation.
    // Subsequent alias changes are serialized by SetMemAccess.
    if (!pages_) {
      std::unique_ptr<Win32PageMapping> pages(new (std::nothrow) Win32PageMapping());
      if (!pages || !pages->open(deviceLuid(dev), Handle())) return false;
      pages_ = std::move(pages);
    }
    return (writable || SupportsWin32ReadOnlyVmm(dev)) && pages_->map(address, bytes, writable, offset);
  }
 private:
  std::optional<Win32PoolBufferId> poolId_;
  std::unique_ptr<Win32PageMapping> pages_;
  void initDeviceMemory() override {
    deviceMemories_ = reinterpret_cast<DeviceMemory*>(this + 1);
    memset(deviceMemories_, 0, NumDevicesWithP2P() * sizeof(DeviceMemory));
  }
};

HRESULT openD3D(const amd::Device& dev, ComPtr<ID3D12Device>& result) {
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(deviceLuid(dev), IID_PPV_ARGS(&adapter));
  if (SUCCEEDED(hr)) hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&result));
  return hr;
}

bool duplicate(HANDLE original, HANDLE& result) {
  DWORD flags = 0;
  return GetHandleInformation(original, &flags) &&
      DuplicateHandle(GetCurrentProcess(), original, GetCurrentProcess(), &result, 0,
                      (flags & HANDLE_FLAG_INHERIT) != 0, DUPLICATE_SAME_ACCESS);
}

amd::Memory* adopt(amd::Context& context, size_t bytes, HANDLE owned, const Win32PoolBufferId* pool = nullptr) {
  auto* owner = new (context) SharedBuffer(context, bytes, owned, pool);
  if (!owner) { CloseHandle(owned); return nullptr; }
  if (!owner->create(nullptr, false, false, true) || !owner->getSvmPtr()) {
    owner->release();
    return nullptr;
  }
  return owner;
}
}

void* OpenNamedExternalHandle(const amd::Device& device, const void* name) {
  if (!name) return nullptr;
  ComPtr<ID3D12Device> d3d;
  HANDLE handle{};
  if (FAILED(openD3D(device, d3d)) ||
      FAILED(d3d->OpenSharedHandleByName(static_cast<const wchar_t*>(name), GENERIC_ALL, &handle))) return nullptr;
  return handle;
}

static cl_int openResource(const amd::Device& dev, HANDLE handle, ComPtr<ID3D12Resource>& resource) {
  ComPtr<ID3D12Device> d3d;
  HRESULT hr = openD3D(dev, d3d);
  if (FAILED(hr)) return hr == E_OUTOFMEMORY ? CL_MEM_OBJECT_ALLOCATION_FAILURE : CL_DEVICE_NOT_AVAILABLE;
  hr = d3d->OpenSharedHandle(handle, IID_PPV_ARGS(&resource));
  if (FAILED(hr)) return hr == E_OUTOFMEMORY ? CL_MEM_OBJECT_ALLOCATION_FAILURE : CL_INVALID_MEM_OBJECT;
  return CL_SUCCESS;
}

cl_int PrepareWin32ExternalResource(const amd::Device& dev, void*& handle, bool& ownsHandle, bool& isTexture) {
  isTexture = false;
  if (!UsesPalWin32Vmm(dev)) return CL_SUCCESS;
  ComPtr<ID3D12Resource> resource;
  const cl_int rc = openResource(dev, handle, resource);
  if (rc != CL_SUCCESS) return rc;
  isTexture = resource->GetDesc().Dimension != D3D12_RESOURCE_DIMENSION_BUFFER;
  if (isTexture && !ownsHandle) {
    // A later mapped array reopens this resource. The caller keeps ownership of its own handle.
    HANDLE owned{};
    if (!duplicate(handle, owned)) return CL_INVALID_MEM_OBJECT;
    handle = owned;
    ownsHandle = true;
  }
  return CL_SUCCESS;
}

cl_int CheckWin32ExternalImage(const amd::Device& dev, amd::Memory& buffer, cl_mem_object_type type,
                               cl_channel_order order, cl_channel_type channel, size_t width, size_t height,
                               size_t depth, unsigned levels, size_t offset) {
  if (!UsesPalWin32Vmm(dev)) return CL_SUCCESS;
  auto* external = buffer.isInterop() ? buffer.getInteropObj()->asExternalMemory() : nullptr;
  if (!external || external->Type() != amd::ExternalMemory::HandleType::D3D12Resource)
    return CL_INVALID_OPERATION;
  ComPtr<ID3D12Resource> resource;
  const cl_int rc = openResource(dev, external->Handle(), resource);
  if (rc != CL_SUCCESS) return rc;
  const auto desc = resource->GetDesc();
  const auto dimension = type == CL_MEM_OBJECT_IMAGE1D ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                       : type == CL_MEM_OBJECT_IMAGE2D ? D3D12_RESOURCE_DIMENSION_TEXTURE2D
                       : type == CL_MEM_OBJECT_IMAGE3D ? D3D12_RESOURCE_DIMENSION_TEXTURE3D
                                                      : D3D12_RESOURCE_DIMENSION_UNKNOWN;
  if (desc.Dimension != dimension || desc.Width != width || desc.Height != (std::max)(size_t(1), height) ||
      desc.DepthOrArraySize != (std::max)(size_t(1), depth) || desc.MipLevels != levels || offset != 0)
    return CL_INVALID_VALUE;
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || desc.DepthOrArraySize != 1 ||
      desc.Format != DXGI_FORMAT_R32_UINT || desc.SampleDesc.Count != 1 ||
      (desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE)) return CL_INVALID_OPERATION;
  if (order != CL_R || channel != CL_UNSIGNED_INT32) return CL_INVALID_VALUE;
  return CL_SUCCESS;
}

static cl_int createPhysical(amd::Context& context, size_t bytes, void* security, const wchar_t* name,
                             const Win32PoolBufferId* pool, amd::Memory*& out) {
  if (context.devices().size() != 1 || !dynamic_cast<OnlineDevice*>(context.devices()[0])) return CL_INVALID_OPERATION;
  ComPtr<ID3D12Device> d3d;
  if (FAILED(openD3D(*context.devices()[0], d3d))) return CL_INVALID_OPERATION;
  D3D12_HEAP_PROPERTIES props{};
  props.Type = D3D12_HEAP_TYPE_DEFAULT;
  props.CreationNodeMask = props.VisibleNodeMask = 1;
  D3D12_RESOURCE_DESC desc{};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  desc.Width = bytes;
  desc.Height = desc.DepthOrArraySize = desc.MipLevels = 1;
  desc.SampleDesc.Count = 1;
  desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  ComPtr<ID3D12Resource> resource;
  HRESULT hr = d3d->CreateCommittedResource(&props, D3D12_HEAP_FLAG_SHARED, &desc,
      D3D12_RESOURCE_STATE_COMMON, nullptr, IID_PPV_ARGS(&resource));
  if (FAILED(hr)) return hr == E_OUTOFMEMORY ? CL_MEM_OBJECT_ALLOCATION_FAILURE : CL_INVALID_OPERATION;
  HANDLE owned{};
  hr = d3d->CreateSharedHandle(resource.Get(), static_cast<SECURITY_ATTRIBUTES*>(security), GENERIC_ALL, name, &owned);
  if (FAILED(hr)) return CL_INVALID_VALUE;
  out = adopt(context, bytes, owned, pool);
  return out ? CL_SUCCESS : CL_MEM_OBJECT_ALLOCATION_FAILURE;
}

cl_int CreateWin32VmmPhysical(amd::Context& context, size_t bytes, void* security, amd::Memory*& out) {
  return createPhysical(context, bytes, security, nullptr, nullptr, out);
}

cl_int CreateWin32PoolBuffer(amd::Context& context, size_t bytes, void* security,
                             const wchar_t* name, const Win32PoolBufferId& id, amd::Memory*& out) {
  return createPhysical(context, bytes, security, name, &id, out);
}

amd::Memory* ImportWin32PoolBuffer(const amd::Device& dev, const wchar_t* name, size_t bytes,
                                  const Win32PoolBufferId& id) {
  ComPtr<ID3D12Device> d3d;
  ComPtr<ID3D12Resource> resource;
  HANDLE owned{};
  if (FAILED(openD3D(dev, d3d)) || FAILED(d3d->OpenSharedHandleByName(name, GENERIC_ALL, &owned))) return nullptr;
  if (SUCCEEDED(d3d->OpenSharedHandle(owned, IID_PPV_ARGS(&resource)))) {
    const auto desc = resource->GetDesc();
    if (desc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER && bytes && desc.Width == bytes)
      return adopt(dev.context(), bytes, owned, &id);
  }
  CloseHandle(owned);
  return nullptr;
}

const Win32PoolBufferId* GetWin32PoolBufferId(const amd::Memory& object) {
  auto* buffer = dynamic_cast<const SharedBuffer*>(&object);
  return buffer ? buffer->poolId() : nullptr;
}

bool ReleaseWin32PoolBuffer(amd::Memory& object) {
  if (!GetWin32PoolBufferId(object)) return false;
  amd::MemObjMap::RemoveMemObj(object.getSvmPtr());
  object.release();
  return true;
}

amd::Memory* ImportWin32VmmPhysical(const amd::Device& dev, void* handle) {
  ComPtr<ID3D12Device> d3d;
  ComPtr<ID3D12Resource> resource;
  if (FAILED(openD3D(dev, d3d)) || FAILED(d3d->OpenSharedHandle(handle, IID_PPV_ARGS(&resource)))) return nullptr;
  const auto desc = resource->GetDesc();
  if (desc.Dimension != D3D12_RESOURCE_DIMENSION_BUFFER || !desc.Width) return nullptr;
  HANDLE owned{};
  return duplicate(handle, owned) ? adopt(dev.context(), desc.Width, owned) : nullptr;
}

bool ExportWin32VmmPhysical(amd::Memory& owner, void** result) {
  auto* buffer = dynamic_cast<SharedBuffer*>(&owner);
  return buffer && result && duplicate(buffer->Handle(), *result);
}
bool IsWin32VmmPhysical(const amd::Memory& owner) {
  const auto* buffer = dynamic_cast<const SharedBuffer*>(&owner);
  return buffer && !buffer->poolId();
}
bool MapWin32VmmPhysical(amd::Memory& owner, const amd::Device& dev, uint64_t address,
                          size_t bytes, bool writable, size_t offset) {
  auto* buffer = dynamic_cast<SharedBuffer*>(&owner);
  return buffer && buffer->map(dev, address, bytes, writable, offset);
}
}
