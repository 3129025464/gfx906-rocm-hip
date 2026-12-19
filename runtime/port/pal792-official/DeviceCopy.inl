// This source is included after the raw resource registry and CopyOnQueue definitions.
#include <cstdio>
namespace {
bool tracePeerCopies() {
  static const bool enabled = [] {
    char flag[2]{};
    return GetEnvironmentVariableA("STRATA_PAL792_PEER_TRACE", flag, sizeof(flag)) == 1 && flag[0] == '1';
  }();
  return enabled;
}

void tracePeerCompletion(uint32_t src, uint32_t dst, uint64_t bytes, const char* route) {
  if (tracePeerCopies())
    std::fprintf(stderr, "[pal-peer] src=%u dst=%u bytes=%llu route=%s\n", src, dst,
                 static_cast<unsigned long long>(bytes), route);
}

bool ParallelModuleSubmissions() noexcept;
template<class Submit>
int WithModuleSubmission(ResourceState&, uint32_t ordinal, bool parallel, Submit&& submit);

bool usePerDeviceCopies() {
  static const bool enabled = [] {
    char value[2]{};
    return GetEnvironmentVariableA("STRATA_PAL792_PARALLEL_COPIES", value, sizeof(value)) != 1 || value[0] != '0';
  }();
  return enabled && ParallelModuleSubmissions();
}

int copySameDevice(ResourceDevice& device, uint32_t ordinal, uint64_t from, uint64_t to, uint64_t bytes) {
  if (from == to || !bytes) return Pal792Ok;
  if (bytes > (from < to ? to - from : from - to)) return Pal792BadArgument;
  for (uint64_t done = 0; done < bytes;) {
    const auto chunk = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
    const auto rc = CopyOnQueue(device, ordinal, from + done, to + done, chunk);
    if (rc != Pal792Ok) return rc;
    done += chunk;
  }
  return Pal792Ok;
}
int copyFromNativePeer(ResourceState&, const ResourceBuffer&, const ResourceBuffer&,
                       uint64_t sourceOffset, uint64_t destVa, uint64_t bytes, bool& submitted);
}

extern "C" int strataPal792CopyDeviceBuffers(Pal792Session session, Pal792Buffer source, uint64_t source_offset,
                                             Pal792Buffer destination, uint64_t destination_offset, uint64_t bytes) {
  bool needsPeerPages = false;
  const auto copy = [&](ResourceState& state, bool shared) -> int {
    std::shared_lock snapshot(state.hostcallRegistry);
    const auto src = state.buffers.find(source), dst = state.buffers.find(destination);
    if (src == state.buffers.end() || dst == state.buffers.end()) return Pal792BadHandle;
    const auto& in = src->second;
    const auto& out = dst->second;
    if (source_offset > in.requested || bytes > in.requested - source_offset ||
        destination_offset > out.requested || bytes > out.requested - destination_offset) return Pal792BadArgument;
    if (!bytes) return Pal792Ok;
    const auto from = in.gpu_va + source_offset, to = out.gpu_va + destination_offset;
    const auto sourceDevice = in.device_index, destinationDevice = out.device_index;
    snapshot.unlock();
    if (sourceDevice == destinationDevice) {
      // The shared registry lock keeps both handles alive. This adapter's queue lock owns
      // its fence, command buffer, and scratch. A waiting GPU on a different adapter can progress.
      return WithModuleSubmission(state, sourceDevice, shared, [&](ResourceDevice& device) {
        return copySameDevice(device, sourceDevice, from, to, bytes);
      });
    }
    if (shared) {
      needsPeerPages = true; // No bytes or commands have been touched. Revalidate under exclusive ownership.
      return Pal792Ok;
    }
    if (in.clientVram && out.clientVram) {
      bool submitted = false;
      const int status = copyFromNativePeer(state, in, out, source_offset, to, bytes, submitted);
      if (submitted && status == Pal792Ok)
        tracePeerCompletion(sourceDevice, destinationDevice, bytes, "native");
      if (submitted || status != Pal792Ok) return status;
    }
    // Both adapters share a single staged host allocation. Hold the registry exclusively through both fences.
    if (!MapTransferPages(state, sourceDevice) || !MapTransferPages(state, destinationDevice)) return Pal792BadDevice;
    for (uint64_t done = 0; done < bytes;) {
      const auto chunk = static_cast<uint32_t>((std::min)(uint64_t(StageBytes), bytes - done));
      int rc = CopyOnQueue(state.devices[sourceDevice], sourceDevice, from + done, state.transfer_va[sourceDevice], chunk);
      if (rc != Pal792Ok) return rc;
      rc = CopyOnQueue(state.devices[destinationDevice], destinationDevice, state.transfer_va[destinationDevice], to + done, chunk);
      if (rc != Pal792Ok) return rc;
      done += chunk;
    }
    tracePeerCompletion(sourceDevice, destinationDevice, bytes, "host");
    return Pal792Ok;
  };
  if (usePerDeviceCopies()) {
    if (RtlDllShutdownInProgress()) return Pal792CompletionUnknown;
    const auto status = WithSession<std::shared_lock<std::shared_mutex>>(session, [&](ResourceState& s) { return copy(s, true); });
    if (status != Pal792Ok || !needsPeerPages) return status;
  }
  return WithSession(session, [&](ResourceState& s) { return copy(s, false); });
}
