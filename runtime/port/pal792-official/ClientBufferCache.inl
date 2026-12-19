// Ordinary local PAL allocations can be expensive to create and destroy under WDDM.
// Keep a small, exact-size cache after ROCclr has synchronized hipFree and removed
// the old pointer from its allocation map. The cached PAL object remains resident,
// so its visible-memory charge remains in ResourceDevice::visible_client_bytes.
constexpr uint64_t ClientBufferCacheLimit = 8 * 1024 * 1024;
constexpr uint64_t ClientBufferCacheMaxRequest = 1024 * 1024;

bool TakeCachedClientBuffer(ResourceState& state, uint32_t ordinal, uint64_t bytes,
                            ResourceBuffer& out) {
    if (ordinal >= state.clientFreeBytes.size() || bytes > ClientBufferCacheMaxRequest) return false;
    for (size_t i = 0; i < state.clientFreeCount; ++i) {
        auto& cached = state.clientFree[i];
        if (cached.device_index != ordinal || cached.requested != bytes || !cached.allocation_size ||
            !cached.visible_charge || !cached.resident)
            continue;
        const auto charge = cached.allocation_size;
        out = cached;
        cached = {};
        for (size_t j = i + 1; j < state.clientFreeCount; ++j) state.clientFree[j - 1] = state.clientFree[j];
        state.clientFree[--state.clientFreeCount] = {};
        state.clientFreeBytes[ordinal] -= charge;
        out.references = 1;
        return true;
    }
    return false;
}

template<class Iterator>
bool ParkClientBuffer(ResourceState& state, Iterator it) {
    auto& buffer = it->second;
    const auto ordinal = buffer.device_index;
    if (!buffer.clientVram || !buffer.resident || !buffer.visible_charge || !buffer.allocation_size ||
        ordinal >= state.clientFreeBytes.size() || buffer.requested > ClientBufferCacheMaxRequest ||
        state.clientFreeCount >= state.clientFree.size() ||
        state.clientFreeBytes[ordinal] > ClientBufferCacheLimit ||
        buffer.allocation_size > ClientBufferCacheLimit - state.clientFreeBytes[ordinal]) return false;
    state.clientFree[state.clientFreeCount++] = buffer;
    state.clientFreeBytes[ordinal] += buffer.allocation_size;
    buffer = {};
    state.buffers.erase(it);
    return true;
}
