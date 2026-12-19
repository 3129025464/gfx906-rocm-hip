#pragma once

#include <hsa/hsa.h>
#include <hsa/hsa_ext_amd.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace peer_hsa {

inline void check(hsa_status_t rc, const char* api) {
    if (rc == HSA_STATUS_SUCCESS) return;
    std::printf("api=%s hsa_status=%d\n", api, static_cast<int>(rc));
    throw std::runtime_error("HSA query failed");
}

struct Device {
    const char* pci;
    hsa_agent_t agent{};
    hsa_amd_memory_pool_t pool{};
};

inline hsa_status_t find_agent(hsa_agent_t agent, void* context) {
    hsa_device_type_t type{};
    auto rc = hsa_agent_get_info(agent, HSA_AGENT_INFO_DEVICE, &type);
    if (rc != HSA_STATUS_SUCCESS || type != HSA_DEVICE_TYPE_GPU) return rc;
    auto get = [agent](hsa_amd_agent_info_t key, uint32_t& value) {
        return hsa_agent_get_info(agent, static_cast<hsa_agent_info_t>(key), &value);
    };
    uint32_t domain = 0, bdf = 0;
    rc = get(HSA_AMD_AGENT_INFO_DOMAIN, domain);
    if (rc != HSA_STATUS_SUCCESS) return rc;
    rc = get(HSA_AMD_AGENT_INFO_BDFID, bdf);
    if (rc != HSA_STATUS_SUCCESS) return rc;
    char bus[32]{};
    std::snprintf(bus, sizeof(bus), "%04x:%02x:%02x.%x", domain, (bdf >> 8) & 255,
                  (bdf >> 3) & 31, bdf & 7);
    auto& dev = *static_cast<Device*>(context);
    if (std::strcmp(bus, dev.pci) == 0) {
        if (dev.agent.handle) return HSA_STATUS_ERROR_INVALID_AGENT;
        dev.agent = agent;
    }
    return HSA_STATUS_SUCCESS;
}

inline hsa_status_t find_pool(hsa_amd_memory_pool_t pool, void* context) {
    hsa_amd_segment_t segment{};
    auto rc = hsa_amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_SEGMENT, &segment);
    if (rc != HSA_STATUS_SUCCESS || segment != HSA_AMD_SEGMENT_GLOBAL) return rc;
    uint32_t flags = 0;
    rc = hsa_amd_memory_pool_get_info(pool, HSA_AMD_MEMORY_POOL_INFO_GLOBAL_FLAGS, &flags);
    if (rc != HSA_STATUS_SUCCESS) return rc;
    // Match ROCclr's GPU VM selection, excluding host and extended fine-grained pools.
    if ((flags & HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_COARSE_GRAINED) &&
        !(flags & (HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_FINE_GRAINED |
                   HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_EXTENDED_SCOPE_FINE_GRAINED))) {
        static_cast<Device*>(context)->pool = pool;
    }
    return HSA_STATUS_SUCCESS;
}

class Pair {
    Device devices[2];
    bool reachable[2]{};
public:
    explicit Pair(const char (&pci)[2][64]) : devices{{pci[0]}, {pci[1]}} {
        // hipGetDeviceCount has already initialized ROCr in the same process.
        for (auto& dev : devices) {
            check(hsa_iterate_agents(find_agent, &dev), "hsa_iterate_agents");
            if (!dev.agent.handle) throw std::runtime_error("no HSA agent matches HIP PCI address");
            check(hsa_amd_agent_iterate_memory_pools(dev.agent, find_pool, &dev),
                  "hsa_amd_agent_iterate_memory_pools");
            if (!dev.pool.handle) throw std::runtime_error("missing GPU coarse-grained memory pool");
        }
        if (devices[0].agent.handle == devices[1].agent.handle ||
            devices[0].pool.handle == devices[1].pool.handle)
            throw std::runtime_error("aliased HSA agents or memory pools");
        for (int reader = 0; reader < 2; ++reader) {
            const int owner = 1 - reader;
            auto query = [&](hsa_amd_agent_memory_pool_info_t key, void* data) {
                check(hsa_amd_agent_memory_pool_get_info(devices[reader].agent, devices[owner].pool,
                                                         key, data), "hsa_amd_agent_memory_pool_get_info");
            };
            hsa_amd_memory_pool_access_t access{};
            uint32_t hops = 0;
            query(HSA_AMD_AGENT_MEMORY_POOL_INFO_ACCESS, &access);
            query(HSA_AMD_AGENT_MEMORY_POOL_INFO_NUM_LINK_HOPS, &hops);
            const char* link = "none";
            if (hops) {
                std::vector<hsa_amd_memory_pool_link_info_t> links(hops);
                query(HSA_AMD_AGENT_MEMORY_POOL_INFO_LINK_INFO, links.data());
                bool pcie = true, xgmi = true;
                for (const auto& hop : links) {
                    pcie &= hop.link_type == HSA_AMD_LINK_INFO_TYPE_PCIE;
                    xgmi &= hop.link_type == HSA_AMD_LINK_INFO_TYPE_XGMI;
                }
                link = pcie ? "pcie" : xgmi ? "xgmi" : "other";
            }
            std::printf("hsa_route reader=%d owner=%d access=%d hops=%u link=%s\n",
                        reader, owner, static_cast<int>(access), hops, link);
            reachable[reader] = hops && (access == HSA_AMD_MEMORY_POOL_ACCESS_ALLOWED_BY_DEFAULT ||
                                         access == HSA_AMD_MEMORY_POOL_ACCESS_DISALLOWED_BY_DEFAULT);
        }
    }

    void require_mapping(int reader, int owner, const void* ptr, size_t bytes, const char* phase) const {
        hsa_amd_pointer_info_t info{};
        info.size = sizeof(info);
        uint32_t count = 0;
        hsa_agent_t* agents = nullptr;
        const auto rc = hsa_amd_pointer_info(ptr, &info, std::malloc, &count, &agents);
        bool mapped = false;
        if (rc == HSA_STATUS_SUCCESS && agents) {
            for (uint32_t i = 0; i < count; ++i)
                mapped |= agents[i].handle == devices[reader].agent.handle;
        }
        std::free(agents);
        check(rc, "hsa_amd_pointer_info");
        const auto base = reinterpret_cast<uintptr_t>(info.agentBaseAddress);
        const auto addr = reinterpret_cast<uintptr_t>(ptr);
        const bool bounds = base && addr >= base && addr-base <= info.sizeInBytes &&
                            bytes <= info.sizeInBytes - (addr-base);
        const bool owned = info.agentOwner.handle == devices[owner].agent.handle;
        const bool coarse = info.global_flags & HSA_AMD_MEMORY_POOL_GLOBAL_FLAG_COARSE_GRAINED;
        std::printf("hsa_mapping reader=%d owner=%d allocation=%s owner_ok=%d mapped=%d "
                    "bounds_ok=%d coarse=%d type=%d\n", reader, owner, phase, owned, mapped,
                    bounds, coarse, static_cast<int>(info.type));
        if (!reachable[reader] || !owned || !mapped || !bounds || !coarse ||
            info.type != HSA_EXT_POINTER_TYPE_HSA)
            throw std::runtime_error("unverified HSA peer mapping, peer launch blocked");
    }
};
} // namespace peer_hsa
