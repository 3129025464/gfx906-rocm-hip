#include "Win32SharedImage.hpp"
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>
#include <mutex>

namespace Pal792Clr::Official {
using Microsoft::WRL::ComPtr;

namespace {
cl_int failed(HRESULT hr, cl_int fallback) {
  if (hr == E_OUTOFMEMORY) return CL_MEM_OBJECT_ALLOCATION_FAILURE;
  if (hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_HUNG ||
      hr == DXGI_ERROR_DEVICE_RESET || hr == DXGI_ERROR_DRIVER_INTERNAL_ERROR) return CL_DEVICE_NOT_AVAILABLE;
  return fallback;
}
}

struct Win32SharedImage::State {
  ComPtr<ID3D12Device> device;
  ComPtr<ID3D12Resource> image;
  ComPtr<ID3D12CommandQueue> queue;
  ComPtr<ID3D12Fence> fence;
  D3D12_RESOURCE_DESC desc{};
  std::mutex lock;
  UINT64 serial = 0;

  cl_int copy(unsigned mip, size_t x, size_t y, size_t z, size_t w, size_t h, size_t depth,
              const void* src, void* dst, size_t pitch, size_t slice) {
    if ((!src && !dst) || mip >= desc.MipLevels || z || depth != 1 || !w || !h) return CL_INVALID_VALUE;
    const auto mw = (std::max)(UINT64{1}, desc.Width >> mip);
    const auto mh = (std::max)(1u, desc.Height >> mip);
    if (x > mw || w > mw - x || y > mh || h > mh - y) return CL_INVALID_VALUE;
    const size_t row = w * sizeof(uint32_t);
    if (!pitch) pitch = row;
    if (pitch < row || (h > 1 && (h - 1) > (SIZE_MAX - row) / pitch)) return CL_INVALID_VALUE;
    const size_t span = (h - 1) * pitch + row;
    const auto host = reinterpret_cast<uintptr_t>(src ? src : dst);
    if ((slice && slice < span) || host > UINTPTR_MAX - (span - 1)) return CL_INVALID_VALUE;

    // The copy footprint describes the region in the staging buffer, never the
    // internal byte layout of the tiled external image.
    auto region = desc;
    region.Width = w;
    region.Height = static_cast<UINT>(h);
    region.MipLevels = 1;
    region.Flags = D3D12_RESOURCE_FLAG_NONE;
    region.Alignment = 0;
    region.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint{};
    UINT rows = 0;
    UINT64 rowBytes = 0, total = 0;
    device->GetCopyableFootprints(&region, 0, 1, 0, &footprint, &rows, &rowBytes, &total);
    if (!total || total == UINT64_MAX || rows != h || rowBytes != row) return CL_INVALID_OPERATION;

    std::lock_guard guard(lock);
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width = total;
    buffer.Height = buffer.DepthOrArraySize = buffer.MipLevels = 1;
    buffer.SampleDesc.Count = 1;
    buffer.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = src ? D3D12_HEAP_TYPE_UPLOAD : D3D12_HEAP_TYPE_READBACK;
    heap.CreationNodeMask = heap.VisibleNodeMask = 1;
    ComPtr<ID3D12Resource> staging;
    HRESULT hr = device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &buffer,
        src ? D3D12_RESOURCE_STATE_GENERIC_READ : D3D12_RESOURCE_STATE_COPY_DEST,
        nullptr, IID_PPV_ARGS(&staging));
    if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);

    auto moveRows = [&](bool upload) -> cl_int {
      void* data = nullptr;
      D3D12_RANGE range{0, upload ? SIZE_T{0} : static_cast<SIZE_T>(total)};
      HRESULT rc = staging->Map(0, &range, &data);
      if (FAILED(rc)) return failed(rc, CL_MAP_FAILURE);
      auto* mapped = static_cast<unsigned char*>(data) + footprint.Offset;
      for (size_t i = 0; i < h; ++i) {
        auto* stagingRow = mapped + i * footprint.Footprint.RowPitch;
        if (upload) std::memcpy(stagingRow, static_cast<const unsigned char*>(src) + i * pitch, row);
        else std::memcpy(static_cast<unsigned char*>(dst) + i * pitch, stagingRow, row);
      }
      D3D12_RANGE written{0, upload ? static_cast<SIZE_T>(total) : SIZE_T{0}};
      staging->Unmap(0, &written);
      return CL_SUCCESS;
    };
    if (src) {
      const cl_int rc = moveRows(true);
      if (rc != CL_SUCCESS) return rc;
    }

    ComPtr<ID3D12CommandAllocator> allocator;
    hr = device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_COPY, IID_PPV_ARGS(&allocator));
    if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);
    ComPtr<ID3D12GraphicsCommandList> list;
    hr = device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_COPY, allocator.Get(), nullptr, IID_PPV_ARGS(&list));
    if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);
    D3D12_TEXTURE_COPY_LOCATION texture{}, linear{};
    texture.pResource = image.Get();
    texture.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    texture.SubresourceIndex = mip;
    linear.pResource = staging.Get();
    linear.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    linear.PlacedFootprint = footprint;
    // The copy queue promotes COMMON and decays it back after this submission.
    if (src) list->CopyTextureRegion(&texture, static_cast<UINT>(x), static_cast<UINT>(y), 0, &linear, nullptr);
    else {
      const D3D12_BOX box{static_cast<UINT>(x), static_cast<UINT>(y), 0, static_cast<UINT>(x+w), static_cast<UINT>(y+h), 1};
      list->CopyTextureRegion(&linear, 0, 0, 0, &texture, &box);
    }
    hr = list->Close();
    if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);
    ID3D12CommandList* lists[] = {list.Get()};
    queue->ExecuteCommandLists(1, lists);
    const UINT64 value = ++serial;
    hr = queue->Signal(fence.Get(), value);
    if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);
    hr = fence->SetEventOnCompletion(value, nullptr); // NULL waits on this thread.
    // If the OS could not allocate an event, keep the command's resources
    // alive while the submitted copy completes or the device is removed.
    if (FAILED(hr)) {
      while (fence->GetCompletedValue() < value && SUCCEEDED(device->GetDeviceRemovedReason())) Sleep(1);
    }
    if (fence->GetCompletedValue() == UINT64_MAX || FAILED(device->GetDeviceRemovedReason())) return CL_DEVICE_NOT_AVAILABLE;
    return src ? CL_SUCCESS : moveRows(false);
  }
};

Win32SharedImage::Win32SharedImage(std::unique_ptr<State> state) : state_(std::move(state)) {}
Win32SharedImage::~Win32SharedImage() = default;

cl_int Win32SharedImage::Open(uint32_t low, int32_t high, void* ntHandle,
                              std::shared_ptr<Win32SharedImage>& out) try {
  if (!ntHandle || ntHandle == INVALID_HANDLE_VALUE) return CL_INVALID_MEM_OBJECT;
  ComPtr<IDXGIFactory4> factory;
  ComPtr<IDXGIAdapter1> adapter;
  HRESULT hr = CreateDXGIFactory1(IID_PPV_ARGS(&factory));
  if (SUCCEEDED(hr)) hr = factory->EnumAdapterByLuid(LUID{low, high}, IID_PPV_ARGS(&adapter));
  if (FAILED(hr)) return failed(hr, CL_DEVICE_NOT_AVAILABLE);
  auto state = std::make_unique<State>();
  hr = D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&state->device));
  if (FAILED(hr)) return failed(hr, CL_DEVICE_NOT_AVAILABLE);
  hr = state->device->OpenSharedHandle(ntHandle, IID_PPV_ARGS(&state->image));
  if (FAILED(hr)) return failed(hr, CL_INVALID_MEM_OBJECT);
  state->desc = state->image->GetDesc();
  const auto& d = state->desc;
  if (d.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE2D || d.Format != DXGI_FORMAT_R32_UINT ||
      d.DepthOrArraySize != 1 || d.SampleDesc.Count != 1) return CL_INVALID_OPERATION;
  D3D12_COMMAND_QUEUE_DESC q{};
  q.Type = D3D12_COMMAND_LIST_TYPE_COPY;
  hr = state->device->CreateCommandQueue(&q, IID_PPV_ARGS(&state->queue));
  if (SUCCEEDED(hr)) hr = state->device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&state->fence));
  if (FAILED(hr)) return failed(hr, CL_OUT_OF_RESOURCES);
  out.reset(new Win32SharedImage(std::move(state)));
  return CL_SUCCESS;
} catch (const std::bad_alloc&) { return CL_OUT_OF_HOST_MEMORY; }

cl_int Win32SharedImage::read(unsigned mip, size_t x, size_t y, size_t z, size_t w, size_t h,
                              size_t depth, void* dst, size_t pitch, size_t slice) {
  return state_->copy(mip, x, y, z, w, h, depth, nullptr, dst, pitch, slice);
}

cl_int Win32SharedImage::write(unsigned mip, size_t x, size_t y, size_t z, size_t w, size_t h,
                               size_t depth, const void* src, size_t pitch, size_t slice) {
  return state_->copy(mip, x, y, z, w, h, depth, src, nullptr, pitch, slice);
}
}
