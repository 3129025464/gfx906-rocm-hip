#pragma once
#include <cstdint>
#include <windows.h>
#include <winternl.h>
#include <d3dkmthk.h>

namespace Pal792Clr::Official {
// Owns a WDDM allocation reference, residency and paging queue for the aliases.
class Win32PageMapping final {
 public:
  Win32PageMapping() = default;
  Win32PageMapping(const Win32PageMapping&) = delete;
  Win32PageMapping& operator=(const Win32PageMapping&) = delete;
  ~Win32PageMapping();
  bool open(LUID luid, HANDLE shared);
  bool map(uint64_t address, size_t bytes, bool writable, size_t offset = 0);
  bool reserveZero(LUID luid, size_t bytes);
  bool unbind(uint64_t address, size_t bytes);
  uint64_t address() const { return reserved_; }
  static bool supportsReadOnly(LUID luid);
 private:
  bool waitPaging(NTSTATUS status, uint64_t fenceValue) const;
  bool openQueue(LUID luid);
  uint64_t reserved_{}, reservedBytes_{};
  bool resident_ = false;
  D3DKMT_HANDLE adapter_{}, device_{}, queue_{}, fence_{}, resource_{}, allocation_{};
};
}
