// One executable for both Linux runtimes. Use LD_LIBRARY_PATH to choose libamdhip64.so.7.
// Exit 0 requires verified bidirectional device reads and writes. Exit 2 means unavailable.
#include "peer-hbm.hip"
#include "hsa-peer.hpp"
#include <algorithm>
#include <chrono>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <vector>

namespace {
constexpr unsigned words = 2u * 1024 * 1024, start = 17, count = words - start - 22;
constexpr unsigned mask = 0xa57c68bdu, guard = 0x17f49b55u;
constexpr size_t bytes = words * sizeof(unsigned);

void check(hipError_t rc, const char* name) {
    if (rc != hipSuccess) {
        std::printf("api=%s status=%d\n", name, static_cast<int>(rc));
        throw std::runtime_error("HIP call failed");
    }
}
#define CALL(name, ...) check(name(__VA_ARGS__), #name)

unsigned* allocate(int device) {
    CALL(hipSetDevice, device);
    void* ptr = nullptr;
    CALL(hipMalloc, &ptr, bytes);
    hipPointerAttribute_t attr{};
    CALL(hipPointerGetAttributes, &attr, ptr);
    if (!ptr || attr.device != device || attr.isManaged || attr.type != hipMemoryTypeDevice)
        throw std::runtime_error("expected device allocation on owner");
    return static_cast<unsigned*>(ptr);
}

unsigned initial(unsigned i, unsigned seed) {
    return (i * 2654435761u) ^ (seed * 1234567u);
}

void verify(const peer_hsa::Pair& pair, int reader, int owner, unsigned* remote,
            unsigned* output, unsigned seed) {
    std::vector<unsigned> host(words, guard);
    CALL(hipSetDevice, reader);
    CALL(hipMemcpy, output, host.data(), bytes, hipMemcpyHostToDevice);
    CALL(hipDeviceSynchronize);
    CALL(hipSetDevice, owner);
    for (unsigned i = 0; i < count; ++i) host[start+i] = initial(i, seed);
    CALL(hipMemcpy, remote, host.data(), bytes, hipMemcpyHostToDevice);
    CALL(hipDeviceSynchronize);
    CALL(hipSetDevice, reader);
    if (reader != owner)
        pair.require_mapping(reader, owner, remote, bytes, seed == 1 ? "before" : "after");
    inspect_peer<<<(count+127)/128, 128>>>(remote + start, output + start, count, mask);
    CALL(hipGetLastError);
    CALL(hipDeviceSynchronize);
    auto errors = [&](int gpu, unsigned* ptr, bool source) {
        CALL(hipSetDevice, gpu);
        CALL(hipMemcpy, host.data(), ptr, bytes, hipMemcpyDeviceToHost);
        unsigned bad = 0;
        for (unsigned j = 0; j < words; ++j) {
            unsigned expected = guard;
            if (j >= start && j < start + count) {
                const unsigned i = j - start, value = initial(i, seed);
                expected = source ? (value ^ mask) : ((value + 0x79bd81adu) ^ (i * 7919u));
            }
            if (host[j] != expected) ++bad;
        }
        return bad;
    };
    const auto reads = errors(reader, output, false);
    const auto writes = errors(owner, remote, true);
    std::printf("reader=%d owner=%d allocation=%s read_errors=%u write_errors=%u payload_words=%u\n",
                reader, owner, seed == 1 ? "before" : "after", reads, writes, count);
    if (reads || writes) throw std::runtime_error("data or guard mismatch");
}

void verify_copy(int src, int dst, int queue, unsigned* from, unsigned* to) {
    using clock = std::chrono::steady_clock;
    constexpr unsigned dest_start = 22;
    constexpr size_t payload = count * sizeof(unsigned);
    constexpr int samples = 21;
    std::vector<unsigned> input(words, guard), result(words, guard);
    long long elapsed[samples]{};
    hipStream_t stream{};
    CALL(hipSetDevice, queue);
    CALL(hipStreamCreateWithFlags, &stream, hipStreamNonBlocking);
    CALL(hipSetDevice, dst);
    CALL(hipMemcpy, to, result.data(), bytes, hipMemcpyHostToDevice);
    CALL(hipDeviceSynchronize);
    unsigned errors = 0;
    // Warm up once. Change the payload between samples to catch stale chunks.
    for (int n = 0; n <= samples && !errors; ++n) {
        for (unsigned i = 0; i < count; ++i)
            input[start+i] = initial(i, 3 + n + 32 * queue + 64 * src);
        CALL(hipSetDevice, src);
        CALL(hipMemcpy, from, input.data(), bytes, hipMemcpyHostToDevice);
        CALL(hipDeviceSynchronize);
        CALL(hipSetDevice, queue);
        const auto begin = clock::now();
        CALL(hipMemcpyPeerAsync, to + dest_start, dst, from + start, src, payload, stream);
        CALL(hipStreamSynchronize, stream);
        const auto end = clock::now();
        if (n) elapsed[n-1] = std::chrono::duration_cast<std::chrono::nanoseconds>(end - begin).count();
        CALL(hipSetDevice, dst);
        CALL(hipMemcpy, result.data(), to, bytes, hipMemcpyDeviceToHost);
        for (unsigned i = 0; i < words; ++i) {
            const unsigned expected = i >= dest_start && i < dest_start + count
                                    ? input[start + i - dest_start] : guard;
            errors += result[i] != expected;
        }
        CALL(hipSetDevice, src);
        CALL(hipMemcpy, result.data(), from, bytes, hipMemcpyDeviceToHost);
        errors += result != input;
    }
    CALL(hipSetDevice, queue);
    CALL(hipStreamDestroy, stream);
    std::printf("copy src=%d dst=%d queue=%d errors=%u bytes=%zu\n", src, dst, queue, errors, payload);
    if (errors) throw std::runtime_error("peer copy or guard mismatch");
    std::sort(elapsed, elapsed + samples);
    std::printf("timing src=%d dst=%d queue=%d samples=%d p50_ns=%lld p95_ns=%lld\n",
                src, dst, queue, samples, elapsed[samples/2], elapsed[(95 * samples + 99)/100 - 1]);
}

void exercise(const int (&can)[2], const peer_hsa::Pair& pair) {
    unsigned* output[2]{}, *before[2]{}, *after[2]{};
    for (int gpu = 0; gpu < 2; ++gpu) {
        output[gpu] = allocate(gpu);
        before[gpu] = allocate(gpu);
        if (output[gpu] == before[gpu]) throw std::runtime_error("aliased allocations");
        verify(pair, gpu, gpu, before[gpu], output[gpu], 1);
    }
    // Keep both grants live while validating allocations from before and after enable.
    for (int reader = 0; reader < 2; ++reader) {
        if (can[reader]) {
            CALL(hipSetDevice, reader);
            CALL(hipDeviceEnablePeerAccess, 1-reader, 0);
        } else std::printf("reader=%d owner=%d peer_kernel=0 reason=access_unavailable\n", reader, 1-reader);
    }
    for (int gpu = 0; gpu < 2; ++gpu) {
        after[gpu] = allocate(gpu);
        if (after[gpu] == output[gpu] || after[gpu] == before[gpu])
            throw std::runtime_error("aliased allocations");
        verify(pair, gpu, gpu, after[gpu], output[gpu], 2);
    }
    for (int reader = 0; reader < 2; ++reader) {
        if (!can[reader]) continue;
        const int owner = 1-reader;
        if (before[owner] == output[reader] || after[owner] == output[reader])
            throw std::runtime_error("aliased peer pointers");
        verify(pair, reader, owner, before[owner], output[reader], 1);
        verify(pair, reader, owner, after[owner], output[reader], 2);
    }
    for (int src = 0; src < 2; ++src)
        for (int queue = 0; queue < 2; ++queue)
            verify_copy(src, 1-src, queue, after[src], after[1-src]);
    for (int reader = 0; reader < 2; ++reader) {
        CALL(hipSetDevice, reader);
        if (can[reader]) CALL(hipDeviceDisablePeerAccess, 1-reader);
    }
    for (int gpu = 0; gpu < 2; ++gpu) {
        CALL(hipSetDevice, gpu);
        CALL(hipFree, output[gpu]);
        CALL(hipFree, before[gpu]);
        CALL(hipFree, after[gpu]);
    }
}
} // namespace

int main() try {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    Dl_info provider{};
    if (!dladdr(reinterpret_cast<void*>(&hipRuntimeGetVersion), &provider) || !provider.dli_fname)
        throw std::runtime_error("HIP provider unresolved");
    Dl_info rocr{};
    if (!dladdr(reinterpret_cast<void*>(&hsa_amd_pointer_info), &rocr) || !rocr.dli_fname)
        throw std::runtime_error("ROCr provider unresolved");
    std::printf("rocr_library=%s\n", rocr.dli_fname);
    int version = 0, total = 0;
    const auto version_rc = hipRuntimeGetVersion(&version);
    std::printf("hip_library=%s header_version=%d hip_version=%d version_status=%d\n",
                provider.dli_fname, HIP_VERSION, version, static_cast<int>(version_rc));
    check(version_rc, "hipRuntimeGetVersion");
    if (version != HIP_VERSION) throw std::runtime_error("HIP runtime and header versions differ");
    const auto rc = hipGetDeviceCount(&total);
    std::printf("device_count_status=%d devices=%d\n", static_cast<int>(rc), total);
    if (rc == hipErrorNoDevice || (rc == hipSuccess && total != 2)) {
        std::puts("result=unavailable reason=need_two_devices");
        return 2;
    }
    check(rc, "hipGetDeviceCount");
    char pci[2][64]{};
    for (int gpu = 0; gpu < 2; ++gpu) {
        hipDeviceProp_t prop{};
        CALL(hipGetDeviceProperties, &prop, gpu);
        CALL(hipDeviceGetPCIBusId, pci[gpu], sizeof(pci[gpu]), gpu);
        std::printf("device=%d pci=%s arch=%s name=%s\n", gpu, pci[gpu], prop.gcnArchName, prop.name);
        if (!pci[gpu][0] || !prop.gcnArchName[0]) throw std::runtime_error("missing device identity");
    }
    if (!std::strcmp(pci[0], pci[1])) throw std::runtime_error("aliased PCI pair");
    if (std::getenv("HSA_OVERRIDE_GFX_VERSION")) throw std::runtime_error("architecture override active");
    int can[2]{-1, -1};
    for (int reader = 0; reader < 2; ++reader) {
        const int owner = 1 - reader;
        int attr = -1;
        CALL(hipSetDevice, reader);
        CALL(hipDeviceCanAccessPeer, &can[reader], reader, owner);
        CALL(hipDeviceGetP2PAttribute, &attr, hipDevP2PAttrAccessSupported, reader, owner);
        std::printf("reader=%d owner=%d capability=%d attr=%d\n", reader, owner, can[reader], attr);
        if ((can[reader] != 0 && can[reader] != 1) || attr != can[reader])
            throw std::runtime_error("inconsistent peer capabilities");
    }
    const peer_hsa::Pair pair(pci);
    exercise(can, pair);
    if (!can[0] || !can[1]) {
        std::puts("result=unavailable reason=bidirectional_access_required");
        return 2;
    }
    std::puts("result=bidirectional_peer_read_write_pass");
    return 0;
} catch (const std::exception& e) {
    std::printf("result=failed reason=%s\n", e.what());
    return 1;
}
