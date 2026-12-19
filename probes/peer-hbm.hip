#include <hip/hip_runtime.h>

// The consumer reads and modifies the owner's allocation and leaves an
// independent transformed result on its own card for comparison.
extern "C" __global__ void inspect_peer(unsigned* owner, unsigned* consumer,
                                        unsigned count, unsigned mask) {
    const unsigned i = blockIdx.x * blockDim.x + threadIdx.x;
    if (i >= count) return;
    const unsigned before = owner[i];
    consumer[i] = (before + 0x79bd81adu) ^ (i * 7919u);
    owner[i] = before ^ mask;
}
