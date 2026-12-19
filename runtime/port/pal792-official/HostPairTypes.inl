// Native SVM pairs are parked only after PAL created both views. All operations use ResourceState's exclusive lock.
using NativeHostBufferMap = std::map<Pal792Buffer, ResourceBuffer>;
struct NativeHostPair {
    uint64_t bytes = 0;
    uint32_t rootDevice = 0;
    uint8_t flags = 0;
    std::array<Pal792Buffer, 2> active{};
    std::array<NativeHostBufferMap::node_type, 2> parked{};
};
