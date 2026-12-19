// HIP VMM operations on ROCclr's existing reservation and allocation registries.
// This is included in Gfx906 so the upstream Device bookkeeping stays in one place.
  void* virtualAlloc(void* hint, size_t bytes, size_t alignment) override try {
    if (!info_.virtualMemoryManagement_ || !bytes) return nullptr;
    std::lock_guard lock(Official::vmmMutex());
    // Match AMD's PAL device-wide internal context. Defer creation until all
    // visible adapters are published, including a reordered HIP_VISIBLE_DEVICES.
    if (!glb_ctx_) {
      auto* shared = new amd::Context(getDevices(CL_DEVICE_TYPE_GPU, false), {});
      if (!shared) return nullptr;
      if (shared->create(nullptr) != CL_SUCCESS) { shared->release(); return nullptr; }
      glb_ctx_ = shared;
    }
    auto& ctx = GlbCtx();
    auto release = [](amd::Buffer* buffer) { buffer->release(); };
    std::unique_ptr<amd::Buffer, decltype(release)> owner(
        new (ctx) amd::Buffer(ctx, CL_MEM_VA_RANGE_AMD, bytes, hint, alignment), release);
    if (!owner) return nullptr;
    if (!owner->create(nullptr, false, true) || !owner->getDeviceMemory(*this)) return nullptr;
    for (auto* device : ctx.devices()) {
      if (device != this && !owner->getDeviceMemory(*device)) return nullptr;
    }
    auto* va = owner->getSvmPtr();
    if (!va || amd::MemObjMap::FindVirtualMemObj(va)) return nullptr;
    amd::MemObjMap::AddVirtualMemObj(va, owner.get());
    owner.release();
    return va;
  } catch (const std::exception& ex) {
    std::fprintf(stderr, "gfx906 PAL VMM reserve: %s\n", ex.what());
    return nullptr;
  }
  bool virtualFree(void* addr) override {
    std::lock_guard lock(Official::vmmMutex());
    auto* owner = amd::MemObjMap::FindVirtualMemObj(addr);
    if (!owner || owner->getSvmPtr() != addr || !owner->subBuffers().empty()) return false;
    // hipMemAddressFree releases the owner on success. Remove before returning so a
    // racing map cannot acquire a reservation already released by the application.
    amd::MemObjMap::RemoveVirtualMemObj(addr);
    return true;
  }
  cl_int virtualMap(void* va, size_t bytes, amd::Memory* physical) override {
    std::lock_guard lock(Official::vmmMutex());
    auto* parent = amd::MemObjMap::FindVirtualMemObj(va);
    if (!parent || !physical || !(physical->getMemFlags() & ROCCLR_MEM_PHYMEM) ||
        !Official::Memory::On(*physical, *this) || bytes > physical->getSize()) return CL_INVALID_VALUE;
    size_t offset = reinterpret_cast<uintptr_t>(va) - reinterpret_cast<uintptr_t>(parent->getSvmPtr());
    if (!bytes || offset % info_.virtualMemAllocGranularityMinimum_ || bytes % info_.virtualMemAllocGranularityMinimum_ ||
        offset > parent->getSize() || bytes > parent->getSize()-offset) return CL_INVALID_VALUE;
    for (auto* view : parent->subBuffers()) {
      if (view->getOrigin() < offset + bytes && offset < view->getOrigin() + view->getSize()) return CL_INVALID_VALUE;
    }
    auto* view = MapMemObjBookkeeping(physical, va, bytes);
    if (!view) return CL_OUT_OF_HOST_MEMORY;
    // A newly mapped range has ProtNone until hipMemSetAccess grants this GPU access.
    // Its PAL reservation remains unmapped. Keep the HIP physical handle and VA linked.
    FinalizeMapMemObjBookkeeping(view, physical, va, false);
    return CL_SUCCESS;
  }
  struct VmmChange {
    Official::Memory& alias;
    Official::Memory* backing;
    amd::Memory& physical;
    const amd::Device& device;
    amd::device::Memory::MemAccess previous;

    bool apply(amd::device::Memory::MemAccess access) const {
      using M = amd::device::Memory;
      if (access != M::kMemAccessNone && Official::IsWin32VmmPhysical(physical)) {
        if (!Official::MapWin32VmmPhysical(physical, device, alias.virtualAddress(), alias.size(),
                                             access == M::kMemAccessReadWrite)) return false;
      } else {
        if (access == M::kMemAccessRead) return false;
        if (access == M::kMemAccessReadWrite && !backing) return false;
        auto* real = access == M::kMemAccessReadWrite ? backing : nullptr;
        if (Official::RemapGpuVa(alias.sessionHandle(), alias.ordinal(), alias.handle(), alias.offset(),
                                 real ? real->handle() : 0, real ? real->offset() : 0, alias.size()) != Pal792Ok)
          return false;
      }
      alias.SetAccess(access);
      return true;
    }
  };
  static bool applyVmmChanges(const std::vector<VmmChange>& changes, amd::device::Memory::MemAccess access) {
    for (size_t i = 0; i < changes.size(); ++i) {
      if (!changes[i].apply(access)) {
        while (i > 0) {
          const auto& previous = changes[--i];
          if (!previous.apply(previous.previous)) LogError("PAL VMM protection rollback failed");
        }
        return false;
      }
    }
    return true;
  }
  cl_int virtualUnmap(void* va, size_t bytes) override {
    std::lock_guard lock(Official::vmmMutex());
    auto* view = amd::MemObjMap::FindMemObj(va);
    if (!view || !view->parent() || view->getSvmPtr() != va || view->getSize() != bytes) return CL_INVALID_VALUE;
    auto* physical = view->getUserData().phys_mem_obj;
    if (!physical) return CL_INVALID_VALUE;
    std::vector<VmmChange> changes;
    // A reservation has one page table per adapter. Release the bookkeeping
    // only after every adapter with access has dropped its mapping.
    for (auto* device : view->parent()->getContext().devices()) {
      auto* alias = Official::Memory::On(*view, *device);
      if (alias && alias->GetAccess() != amd::device::Memory::kMemAccessNone)
        changes.push_back({*alias, Official::Memory::On(*physical, *device), *physical, *device, alias->GetAccess()});
    }
    if (!applyVmmChanges(changes, amd::device::Memory::kMemAccessNone)) return CL_OUT_OF_RESOURCES;
    UnmapMemObjBookkeeping(view, va, true, true);
    return CL_SUCCESS;
  }
  bool SetMemAccess(void* va, size_t bytes, VmmAccess access, VmmLocationType location, int) override {
    if (location != VmmLocationType::kDevice ||
        (access != VmmAccess::kReadWrite && access != VmmAccess::kReadOnly && access != VmmAccess::kNone))
      return false;
    std::lock_guard lock(Official::vmmMutex());
    using Access = amd::device::Memory::MemAccess;
    if (!amd::MemObjMap::FindMemObj(va)) {
      // Graph::ReserveAddress asks every device to record protection before
      // adding the reservation to MemObjMap. PAL records it on the reservation
      // for capture-time validation. Physical pages arrive at graph launch.
      auto* parent = amd::MemObjMap::FindVirtualMemObj(va);
      if (!parent || parent->getSvmPtr() != va || parent->getSize() != bytes) return false;
      auto* reservation = Official::Memory::On(*parent, *this);
      if (!reservation) return false;
      reservation->SetAccess(static_cast<Access>(access));
      return true;
    }
    std::vector<VmmChange> changes;
    auto target = reinterpret_cast<uintptr_t>(va);
    if (!bytes || bytes > UINTPTR_MAX-target) return false;
    const auto end = target+bytes;
    while (target < end) {
      auto* view = amd::MemObjMap::FindMemObj(reinterpret_cast<void*>(target));
      if (!view || !view->parent() || view->getSvmPtr() != reinterpret_cast<void*>(target) ||
          view->getSize() == 0 || view->getSize() > end-target || !view->getUserData().phys_mem_obj) return false;
      auto* physical = Official::Memory::On(*view->getUserData().phys_mem_obj, *this);
      if (!physical && access != VmmAccess::kNone) return false;
      auto* alias = Official::Memory::On(*view, *this);
      if (physical && !alias) return false;
      if (alias && alias->GetAccess() != static_cast<Access>(access))
        changes.push_back({*alias, physical, *view->getUserData().phys_mem_obj, *this, alias->GetAccess()});
      target += view->getSize();
    }
    return applyVmmChanges(changes, static_cast<Access>(access));
  }
  bool GetMemAccess(void* va, VmmAccess* out) const override {
    std::lock_guard lock(Official::vmmMutex());
    auto* view = amd::MemObjMap::FindMemObj(va);
    if (!out || !view || !view->getUserData().phys_mem_obj) return false;
    auto* alias = Official::Memory::On(*view, *this);
    *out = alias ? static_cast<VmmAccess>(alias->GetAccess()) : VmmAccess::kNone;
    return true;
  }
  bool ValidateMemAccess(amd::Memory& owner, bool write) const override {
    auto* alias = Official::Memory::On(owner, *this);
    if (!alias) return false;
    const auto access = alias->GetAccess();
    return access == amd::device::Memory::kMemAccessReadWrite ||
           (!write && access == amd::device::Memory::kMemAccessRead);
  }
