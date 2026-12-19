// Included in the ResidentKernel that owns the driver function. V2 and V3 share exactly one encoder.
  bool batchSafe_ = false;
  bool needsHeap_ = false;
  bool needsHostcall_ = false;
  Pal792Session sessionHandle() const { return session_.handle(); }
  int Encode(const amd::NDRangeKernelCommand& cmd, Official::PreparedLaunch& launch, bool batch) const {
    if (!canDispatch()) return Pal792UnsupportedKernel;
    if (batch && (needsHeap_ || needsHostcall_)) return Pal792BatchUnavailable;
    const auto& sizes = cmd.sizes();
    const auto& sig = signature();
    if ((sig.numParameters() && !cmd.parameters()) || !sizes.dimensions() || sizes.dimensions() > 3 ||
        cmd.cooperativeGroups() || cmd.cooperativeMultiDeviceGroups()) return Pal792BadArgument;
    auto& item = launch.item;
    item.function = function_;
    item.count = sig.numParameters();
    item.geometry = {static_cast<uint32_t>(sizes.dimensions()), {1,1,1}, {1,1,1}, cmd.sharedMemBytes()};
    for (unsigned i = 0; i < item.geometry.dimensions; ++i) {
      if (!sizes.global()[i] || sizes.global()[i] > UINT32_MAX || !sizes.local()[i] ||
          sizes.local()[i] > UINT16_MAX || sizes.offset()[i]) return Pal792BadArgument;
      item.geometry.grid[i] = static_cast<uint32_t>(sizes.global()[i]);
      item.geometry.block[i] = static_cast<uint16_t>(sizes.local()[i]);
    }
    auto* args = launch.inlineArgs.data();
    if (item.count > launch.inlineArgs.size()) {
      if (batch || item.count > 512) return Pal792UnsupportedKernel;
      launch.overflow.reset(new (std::nothrow) Pal792KernelArg[item.count]{});
      if (!launch.overflow) return Pal792OutOfMemory;
      args = launch.overflow.get();
    }
    item.args = args;
    const auto* data = cmd.parameters();
    const auto* memories = sig.numMemories() ? reinterpret_cast<amd::Memory* const*>(
        data + cmd.kernel().parameters().memoryObjOffset()) : nullptr;
    for (unsigned i = 0; i < item.count; ++i) {
      const auto& desc = sig.at(i);
      if (desc.offset_ > sig.paramsSize() || desc.size_ > sig.paramsSize() - desc.offset_) return Pal792BadArgument;
      const auto* field = data + desc.offset_;
      auto& arg = args[i];
      if (desc.type_ != T_POINTER) { arg.value = field; arg.value_bytes = desc.size_; continue; }
      if (desc.size_ != sizeof(uintptr_t) || desc.addressQualifier_ == CL_KERNEL_ARG_ADDRESS_LOCAL ||
          desc.info_.arrayIndex_ >= sig.numMemories()) return Pal792BadArgument;
      uintptr_t ptr{};
      std::memcpy(&ptr, field, sizeof(ptr));
      if (!ptr) continue;
      auto* owner = memories[desc.info_.arrayIndex_];
      if (!owner || !ResolveKernelBuffer(dev_, *owner, ptr, arg)) return Pal792BadArgument;
      if (batch) {
        auto* mem = Official::Memory::On(*owner, dev_);
        if (!mem || mem->direct()) return Pal792BatchUnavailable;
      }
    }
    return Pal792Ok;
  }
  int Launch(const amd::NDRangeKernelCommand& cmd) const {
    Official::PreparedLaunch launch;
    const int status = Encode(cmd, launch, false);
    if (status != Pal792Ok) return status;
    const auto& item = launch.item;
    const auto submit = [&] {
      if (needsHeap_ || needsHostcall_) {
        uint64_t heap = 0;
        uint64_t hostcall = 0;
        if (needsHeap_) {
          const int status = Official::PrepareDeviceHeap(dev_, heap);
          if (status != Pal792Ok) return status;
        }
        if (needsHostcall_) {
          const int status = Official::PrepareQueueHostcall(cmd.queue()->vdev(), hostcall);
          if (status != Pal792Ok) return status;
        }
        return strataPal792LaunchWithServices(sessionHandle(), item, dev_.StackSize(), heap, hostcall);
      }
      return strataPal792LaunchWithStack(sessionHandle(), function_, &item.geometry, item.args,
                                         item.count, dev_.StackSize());
    };
    auto* const timing = KernelHostTiming::Get();
    if (!timing && trace_op_ == WaitFlagTrace::Op::None) return submit();
    const auto* data = cmd.parameters();
    const auto* memories = signature().numMemories() ? reinterpret_cast<amd::Memory* const*>(
          data + cmd.kernel().parameters().memoryObjOffset()) : nullptr;
    const auto trace = PrepareWaitTrace(data, memories, item.args);
    return trace.Measure(ordinal_, dev_.index(), submit, [&](auto begin, auto end, int result) {
      if (timing) timing->Record(timing_slot_, ordinal_, name(), begin, end, result);
    });
  }
