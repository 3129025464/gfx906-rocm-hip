#include "PeerTopology.hpp"
#include <climits>

namespace Pal792Clr::Official {
bool ReadPeerLink(Pal792Session session, uint32_t source, uint32_t dest,
                  const char* sourcePci, const char* destPci,
                  bool topology, bool atomics, PeerLink& result) {
    if (source == dest || !sourcePci || !destPci || !_stricmp(sourcePci, destPci)) return false;
    HMODULE module{};
    // Finish accessing the PAL registry before calling the provider's public API.
    const int acquired = WithSession(session, [&](ResourceState& state) -> int {
        if (source >= state.count || dest >= state.count) return Pal792BadDevice;
        const auto provider = state.devices[source].calls.module;
        if (!provider || provider != state.devices[dest].calls.module ||
            Pal792::ProviderForModule(provider) == Pal792::ProviderId::Unknown) return Pal792DriverUnavailable;
        module = reinterpret_cast<HMODULE>(provider);
        return Pal792Ok;
    });
    if (acquired != Pal792Ok) return false;
    using FromPci = int (*)(int*, const char*);
    using ToPci = int (*)(char*, int, int);
    using GetLink = int (*)(int, int, uint32_t*, uint32_t*);
    using GetAtomic = int (*)(int*, int, int, int);
    const auto fromPci = reinterpret_cast<FromPci>(GetProcAddress(module, "hipDeviceGetByPCIBusId"));
    const auto toPci = reinterpret_cast<ToPci>(GetProcAddress(module, "hipDeviceGetPCIBusId"));
    if (!fromPci || !toPci) return false;
    auto resolve = [&](const char* pci, int& id) {
        char actual[32]{};
        return fromPci(&id, pci) == 0 && id >= 0 && toPci(actual, sizeof(actual), id) == 0 &&
               std::memchr(actual, '\0', sizeof(actual)) && _stricmp(actual, pci) == 0;
    };
    int srcId = -1, dstId = -1;
    if (!resolve(sourcePci, srcId) || !resolve(destPci, dstId) || srcId == dstId) return false;
    PeerLink found{};
    if (topology) {
        const auto get = reinterpret_cast<GetLink>(GetProcAddress(module, "hipExtGetLinkTypeAndHopCount"));
        uint32_t type = UINT32_MAX, hops = UINT32_MAX;
        if (!get || get(srcId, dstId, &type, &hops) != 0 || type > INT_MAX || hops > INT_MAX) return false;
        found.type = static_cast<int>(type);
        found.hops = static_cast<int>(hops);
    }
    if (atomics) {
        const auto get = reinterpret_cast<GetAtomic>(GetProcAddress(module, "hipDeviceGetP2PAttribute"));
        constexpr int nativeAtomicSupported = 2; // hipDeviceP2PAttr in the provider HIP ABI
        int value = -1;
        if (!get || get(&value, nativeAtomicSupported, srcId, dstId) != 0 || (value != 0 && value != 1))
            return false;
        found.atomic = value;
    }
    result = found;
    return true;
}
} // namespace Pal792Clr::Official
