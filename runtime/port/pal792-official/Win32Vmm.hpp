#pragma once
#include "device/device.hpp"
#include <array>

namespace Pal792Clr::Official {
inline constexpr cl_mem_flags Win32SparseImage = 1ull << 48;
inline constexpr size_t SparseR32TileExtent = 128;
inline constexpr size_t SparseTileBytes = 65536;
cl_int BindSparseTile(amd::Image&, const amd::Device&, size_t tile, amd::Memory*, size_t offset);
using Win32PoolKey = std::array<unsigned char, 16>;
struct Win32PoolBufferId { Win32PoolKey pool, allocation; };
cl_int CreateWin32PoolBuffer(amd::Context&, size_t, void* security, const wchar_t* name,
                             const Win32PoolBufferId&, amd::Memory*&);
amd::Memory* ImportWin32PoolBuffer(const amd::Device&, const wchar_t* name, size_t,
                                  const Win32PoolBufferId&);
const Win32PoolBufferId* GetWin32PoolBufferId(const amd::Memory&);
bool ReleaseWin32PoolBuffer(amd::Memory&);
bool UsesPalWin32Vmm(const amd::Device&);
cl_int PrepareWin32ExternalResource(const amd::Device&, void*& handle, bool& ownsHandle, bool& isTexture);
cl_int CheckWin32ExternalImage(const amd::Device&, amd::Memory&, cl_mem_object_type,
                               cl_channel_order, cl_channel_type, size_t width, size_t height, size_t depth,
                               unsigned levels, size_t offset);
const void* GetWin32SurfaceSrd(const amd::device::Memory&);
void* OpenNamedExternalHandle(const amd::Device&, const void* name);
cl_int CreateWin32VmmPhysical(amd::Context&, size_t bytes, void* security, amd::Memory*& out);
amd::Memory* ImportWin32VmmPhysical(const amd::Device&, void* handle);
bool ExportWin32VmmPhysical(amd::Memory&, void** handle);
bool SupportsWin32ReadOnlyVmm(const amd::Device&);
cl_int QueryWin32VmmSharing(const amd::Device&);
bool IsWin32VmmPhysical(const amd::Memory&);
bool MapWin32VmmPhysical(amd::Memory&, const amd::Device&, uint64_t address, size_t bytes, bool writable, size_t offset = 0);
}
