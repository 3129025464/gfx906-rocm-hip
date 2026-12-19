// Model-free, explicit completion on each GPU. Never enables or dereferences peer memory.
#include <hip/hip_runtime.h>
#include <cstdio>
#include <cstdint>
#include <vector>
#define TRY(op) do { hipError_t e=(op); if (e!=hipSuccess) {std::fprintf(stderr,"%s: %s\n",#op,hipGetErrorString(e));return 2;} } while(0)
__global__ void transform(uint32_t* buf, uint32_t n, uint32_t salt) {
    uint32_t i=blockIdx.x*blockDim.x+threadIdx.x;
    if (i<n) buf[i]=(buf[i]^salt)+i;
}
int main() {
    int count=0;
    TRY(hipGetDeviceCount(&count));
    if (count!=2) return 2;
    uint32_t *p[2]{},*host=nullptr;
    constexpr uint32_t max=2097113;
    std::vector<uint32_t> input(max),out(max);
    hipStream_t stream[2]{};
    for (int d=0;d<2;++d) {
        TRY(hipSetDevice(d));TRY(hipStreamCreateWithFlags(&stream[d],hipStreamNonBlocking));
        TRY(hipMalloc(&p[d],max*sizeof(uint32_t)));
    }
    TRY(hipHostMalloc(&host,max*sizeof(uint32_t),hipHostMallocPortable));
    for(int src=0;src<2;++src) for(uint32_t n:{641u,32771u,max}) {
        int dst=1-src;
        size_t bytes=n*sizeof(uint32_t);
        uint32_t a=0xa742fbbbU+src,b=0xe23c098aU+dst;
        for(uint32_t i=0;i<n;++i) input[i]=(i*0x9e3779b9U+n)^src;
        TRY(hipSetDevice(src));
        TRY(hipMemcpy(p[src],input.data(),bytes,hipMemcpyHostToDevice));
        hipLaunchKernelGGL(transform,dim3((n+255)/256),dim3(256),0,stream[src],p[src],n,a);
        TRY(hipGetLastError());
        TRY(hipMemcpyAsync(host,p[src],bytes,hipMemcpyDeviceToHost,stream[src]));
        TRY(hipStreamSynchronize(stream[src]));
        TRY(hipSetDevice(dst));
        TRY(hipMemcpyAsync(p[dst],host,bytes,hipMemcpyHostToDevice,stream[dst]));
        hipLaunchKernelGGL(transform,dim3((n+255)/256),dim3(256),0,stream[dst],p[dst],n,b);
        TRY(hipGetLastError());TRY(hipStreamSynchronize(stream[dst]));
        TRY(hipMemcpy(out.data(),p[dst],bytes,hipMemcpyDeviceToHost));
        size_t errors=0;
        for(uint32_t i=0;i<n;++i) errors+=out[i]!=((((input[i]^a)+i)^b)+i);
        std::printf("PINNED %d->host->%d bytes=%zu errors=%zu\n",src,dst,bytes,errors);
        if (errors) return 1;
    }
    TRY(hipHostFree(host));
    for(int d=0;d<2;++d) {
        TRY(hipSetDevice(d));TRY(hipFree(p[d]));TRY(hipStreamDestroy(stream[d]));
    }
    return 0;
}
