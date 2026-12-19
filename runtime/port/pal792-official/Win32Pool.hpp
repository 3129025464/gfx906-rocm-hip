#pragma once

#include "Win32Vmm.hpp"
#include <windows.h>
#include <memory>
#include <vector>

namespace Pal792Clr::Official {
// Shared mappings contain only a version, pool identity and adapter LUID.
// Each process owns its own HANDLE. The resource names never contain a VA or PID.
class Win32Pool {
 public:
  static std::shared_ptr<Win32Pool> Create(const amd::Device&, void* security);
  static std::shared_ptr<Win32Pool> Open(void* handle);
  ~Win32Pool();
  bool matches(const amd::Device&) const;
  bool imported() const { return imported_; }
  const Win32PoolKey& key() const { return key_; }
  void* exportHandle() const;
  amd::Memory* allocate(amd::Context&, size_t) const;
  bool exportPointer(const amd::Memory&, size_t offset, unsigned char (&data)[64]) const;
  amd::Memory* importPointer(const amd::Device&, const unsigned char (&data)[64], size_t& offset) const;
 private:
  Win32Pool() = default;
  bool copySecurity(const SECURITY_ATTRIBUTES*);
  HANDLE section_{};
  LUID adapter_{};
  Win32PoolKey key_{};
  SECURITY_ATTRIBUTES security_{sizeof(SECURITY_ATTRIBUTES)};
  std::vector<unsigned char> descriptor_;
  bool imported_ = false;
};
}
