bool TraceHostPairReuse() {
    static const bool enabled = [] {
        char value[2]{};
        return GetEnvironmentVariableA("STRATA_PAL792_PIN_TRACE", value, sizeof(value)) == 1 && value[0] == '1';
    }();
    return enabled;
}
bool HostPairEnabled() {
    static const bool enabled = [] {
        char value[2] = {};
        // The qualified dual-adapter allocation path is enabled by default.
        return !(GetEnvironmentVariableA("STRATA_PAL792_HOST_PAIR_CACHE", value, sizeof(value)) == 1 && value[0] == '0');
    }();
    return enabled;
}
int AllocateCachedHostPair(ResourceState& state, uint32_t ordinal, uint64_t bytes, Pal792Buffer owner,
                           HostOptions options, Pal792Buffer* out, uint64_t* va) {
    constexpr uint64_t mib = 1024 * 1024;
    if (!options.pairEligible || !HostPairEnabled() || state.count != 2 || ordinal >= state.count || !out || !va ||
        bytes < mib || bytes > 16 * mib) {
        return NewSvm(state, ordinal, bytes, owner, options, out, va);
    }
    const uint8_t flags = 1 | (options.atomic ? 2 : 0) | (options.interprocess ? 4 : 0);
    const size_t side = owner ? 1 : 0;
    for (auto& pair : state.hostPairs) {
        if (pair.bytes != bytes || pair.flags != flags || !pair.parked[side]) continue;
        const bool sameRoot = owner ? (ordinal != pair.rootDevice && owner == pair.active[0])
                                    : (ordinal == pair.rootDevice && pair.parked[1]);
        if (!sameRoot) continue;
        if (!state.next_id) return Pal792OutOfMemory;
        auto& node = pair.parked[side];
        node.key() = state.next_id++;
        node.mapped().references = 1;
        auto inserted = state.buffers.insert(std::move(node));
        if (!inserted.inserted) {
            node = std::move(inserted.node);
            node.mapped().references = 0;
            return Pal792OperationFailed;
        }
        *out = pair.active[side] = inserted.position->first;
        *va = inserted.position->second.gpu_va;
        if (TraceHostPairReuse()) std::fprintf(stderr, "[pal-host-pair] action=reuse side=%zu device=%u bytes=%llu va=%llx handle=%llu\n", side, ordinal, bytes, *va, *out);
        return Pal792Ok;
    }
    const int status = NewSvm(state, ordinal, bytes, owner, options, out, va);
    if (status != Pal792Ok) return status;
    if (!owner) {
        state.buffers.at(*out).svmPairFlags = flags;
        return status;
    }
    const auto root = state.buffers.find(owner);
    if (root == state.buffers.end() || root->second.svmPairFlags != flags || root->second.gpu_va != *va) return status;
    for (const auto& pair : state.hostPairs) if (pair.active[0] == owner) return status;
    for (auto& pair : state.hostPairs) {
        if (pair.bytes != 0) continue;
        pair.bytes = bytes;
        pair.flags = flags;
        pair.rootDevice = root->second.device_index;
        pair.active = {owner, *out};
        if (TraceHostPairReuse()) std::fprintf(stderr, "[pal-host-pair] action=record root=%llu peer=%llu bytes=%llu va=%llx\n", owner, *out, bytes, *va);
        break;
    }
    return status;
}
