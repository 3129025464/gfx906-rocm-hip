// A running hostcall kernel already holds the session lifetime lock. Only
// the ROCclr listener's memory service can borrow it. Serialize its changes
// to the allocation map with other shared-lock readers preparing dispatches.
template<class Op>
int WithAllocationSession(Pal792Session session, Op&& op) noexcept {
    if (amd::IsHostcallDevMem()) {
        try {
            auto& state = GetResourceState();
            std::lock_guard guard(state.hostcallRegistry);
            if (!state.activeHostcallLaunches || session != state.session) return Pal792BadHandle;
            if (state.quarantined.load()) return Pal792CompletionUnknown;
            return op(state);
        } catch (const std::bad_alloc&) { return Pal792OutOfMemory; }
        catch (...) { GetResourceState().quarantined.store(true); return Pal792CompletionUnknown; }
    }
    return WithSession(session, op);
}

class HostcallLaunchScope {
 public:
    HostcallLaunchScope(ResourceState& state, bool enabled) : state_(state), enabled_(enabled) {
        if (enabled_) { std::lock_guard guard(state_.hostcallRegistry); ++state_.activeHostcallLaunches; }
    }
    ~HostcallLaunchScope() {
        if (enabled_) { std::lock_guard guard(state_.hostcallRegistry); --state_.activeHostcallLaunches; }
    }
 private:
    ResourceState& state_;
    bool enabled_;
};
