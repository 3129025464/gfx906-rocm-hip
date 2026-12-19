    // The HostQueue worker is the only consumer. Read only commands already enqueued. An
    // ineligible lookahead becomes the next ordinary command, including markers and callbacks.
    if (!queue_.empty() && Pal792Clr::Official::KernelBatch::eligible(device_, *command)) {
      Pal792Clr::Official::KernelBatch batch;
      if (batch.add(device_, *command)) {
        while (!batch.full()) {
          auto* next = queue_.dequeue();
          if (!next) break;
          if (!batch.add(device_, *next)) {
            pending = next;
            break;
          }
        }
        if (batch.count() > 1) {
          for (size_t i = 0; i < batch.count(); ++i) {
            auto* submitted = &batch.command(i);
            submitted->retain();
            if (tail) tail->setNext(submitted);
            else head = submitted;
            tail = submitted;
            submitted->setStatus(CL_SUBMITTED);
          }
          batch.submit(device_);
          continue;
        }
      }
    }
