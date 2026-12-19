// OCKL increments amd_signal_t::value for each ready hostcall packet. A
// zero mailbox selects its system-scope atomic path without an SQ interrupt.
class HostcallSignal final : public amd::device::Signal {
 public:
  ~HostcallSignal() override {
    if (RtlDllShutdownInProgress() || !context_) return;
    if (signal_) context_->svmFree(signal_);
    context_->release();
  }
  bool Init(const amd::Device& dev, uint64_t init, WaitState waitState) override {
    if (signal_) return context_->containsDevice(&dev);
    context_ = new amd::Context(amd::Device::getDevices(CL_DEVICE_TYPE_GPU, false), {});
    if (!context_ || context_->create(nullptr) != CL_SUCCESS) return false;
    auto* memory = context_->svmAlloc(sizeof(amd_signal_t), alignof(amd_signal_t),
                                      CL_MEM_SVM_FINE_GRAIN_BUFFER | CL_MEM_SVM_ATOMICS);
    if (!memory) return false;
    signal_ = new (memory) amd_signal_t{};
    signal_->kind = AMD_SIGNAL_KIND_USER;
    Reset(init);
    ws_ = waitState;
    return true;
  }
  void* getHandle() override { return signal_; }
  void Reset(uint64_t value) override { InterlockedExchange64(&signal_->value, value); }
  uint64_t Load() override { return InterlockedCompareExchange64(&signal_->value, 0, 0); }
  uint64_t Wait(uint64_t value, Condition condition, uint64_t timeout) override {
    const auto start = amd::Os::timeNanos();
    for (;;) {
      const auto observed = Load();
      const bool ready = condition == Condition::Ne ? observed != value :
                         condition == Condition::Eq ? observed == value :
                         condition == Condition::Lt ? observed < value : observed >= value;
      if (ready || amd::Os::timeNanos() - start >= timeout) return observed;
      if (ws_ == WaitState::Blocked) Sleep(1);
      else amd::Os::yield();
    }
  }
 private:
  amd::Context* context_{};
  amd_signal_t* signal_{};
};
