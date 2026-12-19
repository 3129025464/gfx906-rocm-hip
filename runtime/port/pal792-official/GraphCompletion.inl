  void submitAccumulate(amd::AccumulateCommand& cmd) override {
    // Graph kernels have already been submitted. Each PAL submission is fenced
    // before returning, so the terminal command only has to join its dependencies.
    // ROCr's opaque external signal handles cannot be waited on by a PAL queue.
    if (!cmd.getDepHwEvents().empty()) {
      cmd.setStatus(CL_INVALID_OPERATION);
    } else {
      for (auto* event : cmd.eventWaitList()) {
        if (event->command().queue() == cmd.queue()) {
          // The worker retires this queue's events in flush(). Waiting here for
          // an earlier event in its own current batch would deadlock the worker.
          if (event->status() >= CL_COMPLETE) continue;
        } else if (cmd.awaitDependency(*event)) {
          continue;
        }
        cmd.setStatus(CL_EXEC_STATUS_ERROR_FOR_EVENTS_IN_WAIT_LIST);
        break;
      }
    }
    // Direct dispatch hands the command its batch and resets the queue's list
    // after this call. The worker path keeps and releases its own list instead.
    if (AMD_DIRECT_DISPATCH && cmd.GetBatchHead()) flush(cmd.GetBatchHead(), true);
  }
