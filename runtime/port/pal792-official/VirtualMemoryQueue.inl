// Called by graph/pool commands. These commands make a mapped VA immediately
// accessible, whereas the explicit HIP VMM API grants access in a later call.
cl_int mapQueueVmm(const amd::Device& dev, void* va, size_t bytes, amd::Memory* physical, bool track) {
  std::lock_guard lock(vmmMutex());
  auto* parent = amd::MemObjMap::FindVirtualMemObj(va);
  if (!parent || !(parent->getMemFlags() & CL_MEM_VA_RANGE_AMD)) return CL_INVALID_VALUE;
  auto* reservation = Memory::On(*parent, dev);
  auto* backing = physical ? Memory::On(*physical, dev) : nullptr;
  const size_t offset = reinterpret_cast<uintptr_t>(va) - reinterpret_cast<uintptr_t>(parent->getSvmPtr());
  if (!reservation || !bytes || !reservation->contains(offset, bytes) ||
      (physical && (!backing || !backing->contains(0, bytes)))) return CL_INVALID_VALUE;
  amd::Memory* view{};
  if (track && physical) {
    for (auto* existing : parent->subBuffers()) {
      if (existing->getOrigin() < offset + bytes && offset < existing->getOrigin() + existing->getSize())
        return CL_INVALID_VALUE;
    }
    view = dev.MapMemObjBookkeeping(physical, va, bytes);
    if (!view) return CL_OUT_OF_HOST_MEMORY;
  } else if (track) {
    view = amd::MemObjMap::FindMemObj(va);
    if (!view || view->parent() != parent || view->getSvmPtr() != va || view->getSize() != bytes)
      return CL_INVALID_VALUE;
  }
  const int rc = RemapGpuVa(reservation->sessionHandle(), reservation->ordinal(), reservation->handle(), offset,
                            backing ? backing->handle() : 0, backing ? backing->offset() : 0, bytes);
  if (rc != Pal792Ok) {
    if (track && physical) view->release();
    return CL_OUT_OF_RESOURCES;
  }
  if (track && physical) {
    dev.FinalizeMapMemObjBookkeeping(view, physical, va, false);
    auto* deviceView = Memory::On(*view, dev);
    if (deviceView) deviceView->SetAccess(amd::device::Memory::kMemAccessReadWrite);
  } else if (track) {
    dev.UnmapMemObjBookkeeping(view, va, true, true);
  }
  return CL_SUCCESS;
}
