// Included after the PAL module implementation so the private ResidentKernel and its argument encoder are shared.
namespace Official {
namespace {
const Pal792ModuleApiV3* batchApi() {
  static const auto table = [] {
    Pal792ModuleApiV3 api{};
    if (strataPal792GetModuleInterface(3, sizeof(api), &api.v2.v1) != Pal792Ok) return Pal792ModuleApiV3{};
    return api;
  }();
  return table.launch_batch ? &table : nullptr;
}
bool enableBatch() {
  // The audited-image optimization is application-specific. Keep generic HIP
  // submission on the normal one-command path unless explicitly requested.
  static const bool enabled = [] {
    char value[3]{};
    return GetEnvironmentVariableA("STRATA_PAL792_BATCH", value, sizeof(value)) == 1 && value[0] == '1';
  }();
  return enabled;
}
void countBatch(unsigned count, int result) {
  static const bool on = [] { char value[3]{}; return GetEnvironmentVariableA("STRATA_PAL792_BATCH_STATS", value, sizeof(value)) == 1 && value[0] == '1'; }();
  if (!on) return;
  static std::atomic<uint64_t> batches{0};
  auto sample = batches.fetch_add(1, std::memory_order_relaxed) + 1;
  if ((sample & (sample - 1)) == 0 || result != Pal792Ok)
    std::fprintf(stderr,"PAL792_V3 batch=%llu items=%u status=%d\n", static_cast<unsigned long long>(sample), count, result);
}
}

bool KernelBatch::eligible(const amd::Device& dev, const amd::Command& command) {
  if (command.type() != CL_COMMAND_NDRANGE_KERNEL || !enableBatch() || !amd::IS_HIP ||
      command.getPktCapturingState() || command.getWaitBits() || !command.eventWaitList().empty() ||
      command.Callback() || command.profilingInfo().enabled_ || KernelHostTiming::Get() || !batchApi()) return false;
  const auto* cmd = dynamic_cast<const amd::NDRangeKernelCommand*>(&command);
  if (!cmd || cmd->cooperativeGroups() || cmd->cooperativeMultiDeviceGroups() || cmd->getAnyOrderLaunchFlag()) return false;
  const auto* kernel = dynamic_cast<const ResidentKernel*>(cmd->kernel().getDeviceKernel(dev));
  return kernel && kernel->batchSafe_;
}
bool KernelBatch::add(const amd::Device& dev, amd::Command& command) {
  if (full() || !eligible(dev, command)) return false;
  auto& cmd = static_cast<amd::NDRangeKernelCommand&>(command);
  const auto* kernel = static_cast<const ResidentKernel*>(cmd.kernel().getDeviceKernel(dev));
  if (count_ && kernel->sessionHandle() != session_) return false;
  auto& prepared = launches_[count_];
  if (kernel->Encode(cmd, prepared, true) != Pal792Ok) return false;
  const auto& candidate = prepared.item;
  // Treat even read/read aliases of the same underlying allocation as a dependency. Views share a handle.
  for (size_t j = 0; j < count_; ++j) {
    const auto& prev = launches_[j].item;
    for (unsigned a = 0; a < candidate.count; ++a) {
      const auto id = candidate.args[a].buffer;
      if (id) for (unsigned b = 0; b < prev.count; ++b) if (id == prev.args[b].buffer) return false;
    }
  }
  session_ = kernel->sessionHandle();
  commands_[count_++] = &cmd;
  return true;
}
void KernelBatch::submit(const amd::Device& dev) {
  std::array<Pal792ModuleBatchItem,Pal792MaxBatchItems> items{};
  for (size_t i = 0; i < count_; ++i) items[i] = launches_[i].item;
  auto result = batchApi()->launch_batch(session_, items.data(), static_cast<uint32_t>(count_));
  countBatch(static_cast<unsigned>(count_), result);
  if (result == Pal792BatchUnavailable) {
    // This is the single V3 status that certifies no command was submitted. Never replay a completed prefix.
    for (size_t i = 0; i < count_; ++i) SubmitModuleKernel(dev, *commands_[i]);
  } else if (result != Pal792Ok) {
    for (size_t i = 0; i < count_; ++i) commands_[i]->setStatus(CL_OUT_OF_RESOURCES);
    LogPrintfError("PAL 792 V3 launch of %u commands failed (%d)", static_cast<unsigned>(count_), result);
  }
}
} // namespace Official
