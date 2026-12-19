// PAL IDevice vtable positions and ABI match both admitted AMD Windows layouts.
// Use only addresses read from these devices' verified tables.
constexpr rva::Pair PeerCompatibilityEntry{0x4ff6e0, 0x4b0b10};
constexpr rva::Pair PeerSizeEntry{0x4f4390, 0x4a59c0};
constexpr rva::Pair PeerOpenEntry{0x4f7e60, 0x4a91f0};
using PeerCompatibility = Pal::Result (*)(Pal::IDevice*, const Pal::IDevice&, Pal::GpuCompatibilityInfo*);
static_assert(sizeof(Pal::GpuCompatibilityInfo) == sizeof(uint32_t));
static_assert(sizeof(Pal::PeerGpuMemoryOpenInfo) == sizeof(void*));

bool queryPeerPermissions(ResourceDevice& reader, const ResourceDevice& owner,
                          Pal::GpuCompatibilityInfo& info, Pal::Result& result) {
  result = Pal::Result::ErrorUnknown;
  const auto module = reader.calls.module;
  if (!reader.device || !owner.device || module != owner.calls.module || !module ||
      Pal792::ProviderForModule(module) == Pal792::ProviderId::Unknown) return false;
  const auto address = ReadObjectMethod(reader.device, module, 15 * sizeof(void*));
  if (!PeerCompatibilityEntry.Matches(module, address)) return false;
  result = reinterpret_cast<PeerCompatibility>(address)(reader.device, *owner.device, &info);
  return result == Pal::Result::Success;
}

bool canReadPeer(ResourceDevice& reader, const ResourceDevice& owner, uint32_t ownerIndex) {
  auto& cached = reader.peerReadAccess[ownerIndex];
  if (cached) return cached > 0;
  Pal::GpuCompatibilityInfo info{};
  Pal::Result result{};
  const bool queried = queryPeerPermissions(reader, owner, info, result);
  if (tracePeerCopies())
    std::fprintf(stderr, "[pal-compat] owner=%u result=%d read=%d write=%d\n", ownerIndex,
                 static_cast<int>(result), queried ? int(info.flags.peerTransferRead) : -1,
                 queried ? int(info.flags.peerTransferWrite) : -1);
  if (!queried) return false;
  // The destination queue reads this source allocation, so peer write access is not required.
  cached = info.flags.peerTransferRead ? 1 : -1;
  return cached > 0;
}

// An opened peer allocation has a VA in the destination device. Its lifetime
// covers the complete destination queue fence; it never becomes a public pointer.
int copyFromNativePeer(ResourceState& state, const ResourceBuffer& source, const ResourceBuffer& dest,
                       uint64_t sourceOffset, uint64_t destVa, uint64_t bytes, bool& submitted) {
  const auto src = source.device_index, dst = dest.device_index;
  auto& reader = state.devices[dst];
  const auto module = reader.calls.module;
  if (!canReadPeer(reader, state.devices[src], src)) return Pal792Ok;
  const auto sizeAddress = ReadObjectMethod(reader.device, module, 57 * sizeof(void*));
  const auto openAddress = ReadObjectMethod(reader.device, module, 58 * sizeof(void*));
  if (!PeerSizeEntry.Matches(module, sizeAddress) || !PeerOpenEntry.Matches(module, openAddress)) return Pal792Ok;
  const Pal::PeerGpuMemoryOpenInfo info{static_cast<Pal::IGpuMemory*>(source.native.object)};
  ResourceBuffer alias;
  size_t allocated = 0;
  const int rc = CreateOwnedObject(reader, &info, reinterpret_cast<DeviceCalls::SizeCall>(sizeAddress),
      reinterpret_cast<DeviceCalls::CreateCall>(openAddress), rva::DestroyGpuMemory, alias.native, &allocated);
  // Resource exhaustion or an unshareable allocation still permits the staged copy.
  if (rc != Pal792Ok) return Pal792Ok;
  const auto objectOffset = reinterpret_cast<uintptr_t>(alias.native.object) - reinterpret_cast<uintptr_t>(alias.native.storage);
  std::array<uint64_t, 3> desc{};
  if (allocated - objectOffset < sizeof(void*) + sizeof(desc)) {
    alias.native.reset();
    return Pal792Ok;
  }
  std::memcpy(desc.data(), static_cast<const std::byte*>(alias.native.object) + sizeof(void*), sizeof(desc));
  const auto [address, physicalSize, clientSize] = desc;
  constexpr uint64_t addressLimit = uint64_t{1} << 48;
  if (!address || address % BufferAlignment || address >= addressLimit ||
      physicalSize > addressLimit - address || physicalSize < clientSize || clientSize < source.requested) {
    alias.native.reset();
    return Pal792Ok;
  }
  Pal::GpuMemoryRef ref{};
  ref.pGpuMemory = static_cast<Pal::IGpuMemory*>(alias.native.object);
  if (reader.add(reader.device, 1, &ref, static_cast<Pal::IQueue*>(reader.queue.object),
                 Pal::GpuMemoryRefCantTrim) != Pal::Result::Success) {
    alias.native.reset();
    return Pal792Ok;
  }
  alias.resident = true;
  submitted = true;
  // If submission completion is unknown the existing session poisoning path
  // abandons the native resources together. Never free memory still in use.
  const int status = copySameDevice(reader, dst, address + sourceOffset, destVa, bytes);
  DropBuffer(reader, alias);
  return status;
}
