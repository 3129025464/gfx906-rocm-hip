#include "Memory.hpp"
#include <windows.h>
#include <algorithm>
#include <cstring>
#include <map>
#include <set>

namespace Pal792Clr::Official {
namespace {
struct Advice {
  bool readMostly = false;
  int preferred = amd::InvalidDeviceId;
  int prefetched = amd::InvalidDeviceId;
  std::set<int> accessedBy;
  bool operator==(const Advice&) const = default;
};

struct Range {
  amd::Memory* owner{};
  Memory* first{};
  size_t begin{}, end{};
  bool managed{};
};

bool lookup(const void* ptr, size_t bytes, Range& range) {
  size_t offset{};
  auto* owner = amd::MemObjMap::FindMemObj(ptr, &offset);
  if (!owner || !owner->numDevices() || !bytes || offset >= owner->getSize() ||
      bytes > owner->getSize() - offset) return false;
  auto* first = dynamic_cast<Memory*>(owner->getOriginalDeviceMemory());
  if (!first) return false;
  const auto flags = owner->getMemFlags();
  const bool managed = first->direct() && (flags & CL_MEM_SVM_FINE_GRAIN_BUFFER) &&
      (flags & (CL_MEM_USE_HOST_PTR | CL_MEM_ALLOC_HOST_PTR));
  static const size_t page = [] { SYSTEM_INFO info{}; GetSystemInfo(&info); return size_t(info.dwPageSize); }();
  const auto address = reinterpret_cast<uintptr_t>(ptr);
  const size_t end = offset + bytes;
  const size_t tail = (page - ((address % page + bytes % page) % page)) % page;
  range = {owner, first, offset - (std::min)(offset, size_t(address % page)),
           end + (std::min)(tail, owner->getSize() - end), managed};
  return true;
}

bool hasView(const Range& range, const amd::Device& device) {
  const auto* view = Memory::On(*range.owner, device);
  return view && view->direct() && view->virtualAddress() == range.first->virtualAddress();
}

std::mutex policyMutex;
}

// Hints belong to the shared allocation, irrespective of the submitting GPU.
// Boundaries are offsets of CPU pages inside the allocation. They do not
// describe migration. All PAL fine-grained views refer to the same host pages.
struct ManagedPolicy {
  std::map<size_t, Advice> segments{{0, {}}};

  template<class F> void update(const Range& range, F change) {
    auto next = segments;
    const auto split = [&](size_t at) {
      return next.try_emplace(at, std::prev(next.upper_bound(at))->second).first;
    };
    const auto stop = split(range.end);
    for (auto it = split(range.begin); it != stop; ++it) change(it->second);
    for (auto it = std::next(next.begin()); it != next.end();) {
      if (it->first == range.owner->getSize() || it->second == std::prev(it)->second) it = next.erase(it);
      else ++it;
    }
    segments.swap(next);
  }

  Advice common(const Range& range) const {
    auto it = std::prev(segments.upper_bound(range.begin));
    Advice result = it->second;
    for (++it; it != segments.end() && it->first < range.end; ++it) {
      const auto& a = it->second;
      result.readMostly = result.readMostly && a.readMostly;
      if (a.preferred != result.preferred) result.preferred = amd::InvalidDeviceId;
      if (a.prefetched != result.prefetched) result.prefetched = amd::InvalidDeviceId;
      std::erase_if(result.accessedBy, [&](int id) { return !a.accessedBy.contains(id); });
    }
    return result;
  }
};

bool Memory::AdviseManaged(const void* ptr, size_t bytes, amd::MemoryAdvice advice,
                           const amd::Device& target, int location) try {
  Range r;
  if (!lookup(ptr, bytes, r) || !r.managed) return false;
  // The locked shared pages have fixed fine-grained coherence. A mode change
  // cannot be granted without a new mapping and a coherency transition.
  if (advice == amd::SetCoarseGrain || advice == amd::UnsetCoarseGrain) return advice == amd::UnsetCoarseGrain;
  if (advice < amd::SetReadMostly || advice > amd::UnsetAccessedBy) return false;
  if (advice == amd::SetAccessedBy && location != amd::CpuDeviceId && !hasView(r, target)) return false;
  std::lock_guard lock(policyMutex);
  auto& policy = r.first->managedPolicy_;
  if (!policy) policy = std::make_shared<ManagedPolicy>();
  policy->update(r, [&](Advice& a) {
    switch (advice) {
      case amd::SetReadMostly: a.readMostly = true; break;
      case amd::UnsetReadMostly: a.readMostly = false; break;
      case amd::SetPreferredLocation: a.preferred = location; break;
      case amd::UnsetPreferredLocation: a.preferred = amd::InvalidDeviceId; break;
      case amd::SetAccessedBy: a.accessedBy.insert(location); break;
      case amd::UnsetAccessedBy: a.accessedBy.erase(location); break;
      default: break;
    }
  });
  return true;
} catch (const std::bad_alloc&) { return false; }

bool Memory::PrefetchManaged(const void* ptr, size_t bytes, const amd::Device* target, int location) try {
  Range r;
  if (!lookup(ptr, bytes, r) || !r.managed || (target && !hasView(r, *target))) return false;
  if (!target) {
    WIN32_MEMORY_RANGE_ENTRY entry{const_cast<void*>(ptr), bytes};
    // Windows may disregard the hint. These owned PAL pages are already resident.
    PrefetchVirtualMemory(GetCurrentProcess(), 1, &entry, 0);
  }
  std::lock_guard lock(policyMutex);
  auto& policy = r.first->managedPolicy_;
  if (!policy) policy = std::make_shared<ManagedPolicy>();
  policy->update(r, [&](Advice& a) { a.prefetched = location; });
  return true;
} catch (const std::bad_alloc&) { return false; }

bool Memory::QueryManaged(void** out, size_t* sizes, int* attrs, size_t count,
                          const void* ptr, size_t bytes) try {
  Range r;
  if (!out || !sizes || !attrs || !count || !lookup(ptr, bytes, r)) return false;
  for (size_t i = 0; i < count; ++i) {
    if (!out[i] || !sizes[i] || sizes[i] % sizeof(int)) return false;
    if (attrs[i] != amd::CoherencyMode &&
        (!r.managed || attrs[i] < amd::ReadMostly || attrs[i] > amd::LastPrefetchLocation)) return false;
    if (attrs[i] != amd::AccessedBy && sizes[i] != sizeof(int)) return false;
  }
  std::lock_guard lock(policyMutex);
  Advice a = r.first->managedPolicy_ ? r.first->managedPolicy_->common(r) : Advice{};
  for (size_t i = 0; i < count; ++i) {
    int value;
    switch (attrs[i]) {
      case amd::CoherencyMode: value = (r.owner->getMemFlags() & CL_MEM_SVM_FINE_GRAIN_BUFFER) ? 0 : 1; break;
      case amd::ReadMostly: value = a.readMostly; break;
      case amd::PreferredLocation: value = a.preferred; break;
      case amd::LastPrefetchLocation: value = a.prefetched; break;
      case amd::AccessedBy: {
        auto next = a.accessedBy.begin();
        for (size_t offset = 0; offset < sizes[i]; offset += sizeof(value)) {
          value = next == a.accessedBy.end() ? amd::InvalidDeviceId : *next++;
          std::memcpy(static_cast<char*>(out[i]) + offset, &value, sizeof(value));
        }
        continue;
      }
      default: return false;
    }
    std::memcpy(out[i], &value, sizeof(value));
  }
  return true;
} catch (const std::bad_alloc&) { return false; }
}
