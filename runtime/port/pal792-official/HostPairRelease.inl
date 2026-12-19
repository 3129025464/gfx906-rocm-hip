// map node handles transfer ownership without allocating or copying a PAL object.
bool ParkHostPairBuffer(ResourceState& state, NativeHostBufferMap::iterator it) {
    for (auto& pair : state.hostPairs) {
        for (size_t side = 0; side < pair.active.size(); ++side) {
            if (pair.active[side] == it->first) {
                pair.active[side] = 0;
                pair.parked[side] = state.buffers.extract(it);
                return true;
            }
        }
    }
    return false;
}
void DestroyParkedHostView(ResourceState& state, NativeHostBufferMap::node_type& node) {
    if (node) {
        auto& buffer = node.mapped();
        DropBuffer(state.devices[buffer.device_index], buffer);
        node = {};
    }
}

void DestroyHostPairs(ResourceState& state) {
    // All peer mappings must release pReservedGpuVaOwner before any root is destroyed.
    // This includes pairs outside the cache, such as a fifth outstanding allocation.
    for (auto& pair : state.hostPairs) DestroyParkedHostView(state, pair.parked[1]);
    for (auto it = state.buffers.begin(); it != state.buffers.end();) {
        if (it->second.svmPeer) {
            DropBuffer(state.devices[it->second.device_index], it->second);
            it = state.buffers.erase(it);
        } else {
            ++it;
        }
    }
    for (auto& pair : state.hostPairs) {
        DestroyParkedHostView(state, pair.parked[0]);
        pair = {};
    }
}
