#include <hip/hip_runtime.h>

extern "C" __global__ void strata_hip72_check(const float* input, float* output, unsigned int count) {
    unsigned int index = blockIdx.x * blockDim.x + threadIdx.x;
    if (index < count) {
        output[index] = input[index] * 2.0f + 1.0f;
    }
}
