#include "Win32Pool.hpp"
#include <bcrypt.h>
#include <cstring>
#include <string>

namespace Pal792Clr::Official {
namespace {
constexpr uint32_t poolMagic = 0x504D4857;
constexpr uint32_t pointerMagic = 0x414D4857;
struct PoolHeader {
  uint32_t magic, version;
  Win32PoolKey key;
  LUID adapter;
};
struct PointerData {
  uint32_t magic, version;
  Win32PoolBufferId id;
  uint64_t bytes, offset, reserved;
};
static_assert(sizeof(PointerData) == 64);
bool randomKey(Win32PoolKey& key) {
  return BCryptGenRandom(nullptr, key.data(), static_cast<ULONG>(key.size()),
                         BCRYPT_USE_SYSTEM_PREFERRED_RNG) == 0;
}
std::wstring resourceName(const Win32PoolBufferId& id) {
  constexpr wchar_t digits[] = L"0123456789abcdef";
  std::wstring name = L"Local\\ROCm-Pool-";
  for (const auto* field : {&id.pool, &id.allocation}) {
    for (const auto byte : *field) {
      name.push_back(digits[byte >> 4]);
      name.push_back(digits[byte & 0xf]);
    }
  }
  return name;
}
}

Win32Pool::~Win32Pool() {
  if (section_) CloseHandle(section_);
}

bool Win32Pool::copySecurity(const SECURITY_ATTRIBUTES* attributes) {
  if (!attributes) return true;
  if (attributes->nLength != sizeof(*attributes)) return false;
  security_.bInheritHandle = attributes->bInheritHandle;
  auto* sd = attributes->lpSecurityDescriptor;
  if (!sd) return true;
  SECURITY_DESCRIPTOR_CONTROL control{};
  DWORD revision{}, bytes{};
  if (!IsValidSecurityDescriptor(sd) || !GetSecurityDescriptorControl(sd, &control, &revision)) return false;
  if (control & SE_SELF_RELATIVE) {
    bytes = GetSecurityDescriptorLength(sd);
    descriptor_.resize(bytes);
    std::memcpy(descriptor_.data(), sd, bytes);
  } else {
    if (MakeSelfRelativeSD(sd, nullptr, &bytes) || GetLastError() != ERROR_INSUFFICIENT_BUFFER) return false;
    descriptor_.resize(bytes);
    if (!MakeSelfRelativeSD(sd, descriptor_.data(), &bytes)) return false;
  }
  security_.lpSecurityDescriptor = descriptor_.data();
  return true;
}

std::shared_ptr<Win32Pool> Win32Pool::Create(const amd::Device& device, void* security) {
  auto pool = std::shared_ptr<Win32Pool>(new Win32Pool());
  if (!pool->copySecurity(static_cast<SECURITY_ATTRIBUTES*>(security)) || !randomKey(pool->key_)) return {};
  pool->adapter_ = {device.info().luidLowPart_, static_cast<LONG>(device.info().luidHighPart_)};
  auto privateSecurity = pool->security_;
  privateSecurity.bInheritHandle = FALSE;
  pool->section_ = CreateFileMappingW(INVALID_HANDLE_VALUE, &privateSecurity, PAGE_READWRITE,
                                     0, sizeof(PoolHeader), nullptr);
  if (!pool->section_) return {};
  void* view = MapViewOfFile(pool->section_, FILE_MAP_WRITE, 0, 0, sizeof(PoolHeader));
  if (!view) return {};
  const PoolHeader header{poolMagic, 1, pool->key_, pool->adapter_};
  std::memcpy(view, &header, sizeof(header));
  UnmapViewOfFile(view);
  HANDLE readOnly{};
  if (!DuplicateHandle(GetCurrentProcess(), pool->section_, GetCurrentProcess(), &readOnly,
                       FILE_MAP_READ, FALSE, 0)) return {};
  CloseHandle(pool->section_);
  pool->section_ = readOnly;
  return pool;
}

std::shared_ptr<Win32Pool> Win32Pool::Open(void* handle) {
  auto pool = std::shared_ptr<Win32Pool>(new Win32Pool());
  if (!DuplicateHandle(GetCurrentProcess(), handle, GetCurrentProcess(), &pool->section_,
                       FILE_MAP_READ, FALSE, 0)) return {};
  const void* view = MapViewOfFile(pool->section_, FILE_MAP_READ, 0, 0, sizeof(PoolHeader));
  if (!view) return {};
  PoolHeader header{};
  std::memcpy(&header, view, sizeof(header));
  UnmapViewOfFile(view);
  if (header.magic != poolMagic || header.version != 1 || header.key == Win32PoolKey{}) return {};
  pool->key_ = header.key;
  pool->adapter_ = header.adapter;
  pool->imported_ = true;
  return pool;
}

bool Win32Pool::matches(const amd::Device& device) const {
  return adapter_.LowPart == device.info().luidLowPart_ &&
         adapter_.HighPart == static_cast<LONG>(device.info().luidHighPart_);
}

void* Win32Pool::exportHandle() const {
  HANDLE copy{};
  if (imported_ || !DuplicateHandle(GetCurrentProcess(), section_, GetCurrentProcess(), &copy,
                                    FILE_MAP_READ, security_.bInheritHandle, 0)) return nullptr;
  return copy;
}

amd::Memory* Win32Pool::allocate(amd::Context& context, size_t bytes) const {
  Win32PoolBufferId id{key_, {}};
  if (imported_ || !randomKey(id.allocation)) return nullptr;
  amd::Memory* memory{};
  auto security = security_;
  security.bInheritHandle = FALSE;
  if (CreateWin32PoolBuffer(context, bytes, &security, resourceName(id).c_str(), id, memory) != CL_SUCCESS) return nullptr;
  if (!amd::MemObjMap::TryAddMemObjRange(memory)) {
    memory->release();
    return nullptr;
  }
  return memory;
}

bool Win32Pool::exportPointer(const amd::Memory& memory, size_t offset, unsigned char (&data)[64]) const {
  const auto* id = GetWin32PoolBufferId(memory);
  if (imported_ || !id || id->pool != key_ || offset >= memory.getSize()) return false;
  const PointerData descriptor{pointerMagic, 1, *id, memory.getSize(), offset, 0};
  std::memcpy(data, &descriptor, sizeof(descriptor));
  return true;
}

amd::Memory* Win32Pool::importPointer(const amd::Device& device, const unsigned char (&data)[64],
                                     size_t& offset) const {
  PointerData descriptor{};
  std::memcpy(&descriptor, data, sizeof(descriptor));
  if (!imported_ || descriptor.magic != pointerMagic || descriptor.version != 1 || descriptor.reserved ||
      descriptor.id.pool != key_ || descriptor.id.allocation == Win32PoolKey{} ||
      descriptor.offset >= descriptor.bytes) return nullptr;
  offset = descriptor.offset;
  auto* memory = ImportWin32PoolBuffer(device, resourceName(descriptor.id).c_str(), descriptor.bytes, descriptor.id);
  if (memory && !amd::MemObjMap::TryAddMemObjRange(memory)) {
    memory->release();
    return nullptr;
  }
  return memory;
}
}
