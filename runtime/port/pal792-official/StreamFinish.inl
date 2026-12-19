// Included inside namespace amd in the official PAL HostQueue translation unit.
// PAL waits its operation fence before returning to this queue. Snapshot at submission of
// this in-order marker so errors from commands submitted after it stay for the next sync.
class StreamErrorMarker final : public Marker {
 public:
  explicit StreamErrorMarker(HostQueue& queue) : Marker(queue, false, nullWaitList, nullptr, true) {
    // An invisible marker already flushes itself in both HostQueue paths.
    markQueueNotified();
  }
  void submit(device::VirtualDevice& vdev) override {
    result_.store(queue()->streamErrors().read(true), std::memory_order_release);
    Marker::submit(vdev);
  }
  cl_int result() const { return result_.load(std::memory_order_acquire); }
 private:
  std::atomic<cl_int> result_{CL_SUCCESS};
};
static_assert(sizeof(StreamErrorMarker) <= sizeof(ComputeCommand), "marker must fit the command pool");

void HostQueue::finish(bool cpu_wait) { finishImpl(cpu_wait, nullptr); }

cl_int HostQueue::finishWithStatus(bool cpu_wait) {
  cl_int result = CL_SUCCESS;
  finishImpl(cpu_wait, &result);
  return result;
}
