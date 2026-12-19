#include <hip/hip_runtime.h>
#include <hip/hip_fp16.h>
#include <hipblas/hipblas.h>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#define CHECK(e) do { int code=int(e); if(code){fprintf(stderr,"FAIL %s: %d\n",#e,code);return 1;} }while(0)
// Test integers are exactly representable in FP16, BF16 and FP32.
uint16_t encode(float f,bool bf){
    if(bf){ uint32_t bits; memcpy(&bits,&f,4); return uint16_t(bits>>16); }
    __half h=__float2half(f); uint16_t bits; memcpy(&bits,&h,2); return bits;
}
int main(int argc,char**argv){
    if(argc!=3)return 64;
    const bool bf=strcmp(argv[2],"bf16")==0;
    if(!bf && strcmp(argv[2],"fp16")!=0)return 64;
    const int dev=atoi(argv[1]); CHECK(hipSetDevice(dev)); char pci[64]; CHECK(hipDeviceGetPCIBusId(pci,sizeof(pci),dev));
    hipblasHandle_t h; CHECK(hipblasCreate(&h));
    const hipDataType dtype=bf?HIP_R_16BF:HIP_R_16F;
    for(int mode=0;mode<2;mode++){
        int m=mode?33:64,n=mode?19:64,k=mode?17:320,lda=mode?k:m;
        std::vector<uint16_t>a(m*k),b(k*n); constexpr int g=16;
        std::vector<float>c(m*n+2*g,12345.f),ref=c;
        auto av=[](int i,int p){return float((3*i+5*p)%11-5);};
        auto bv=[](int p,int j){return float((7*p+3*j)%9-4);};
        for(int p=0;p<k;p++){
            for(int i=0;i<m;i++)a[mode?p+i*k:i+p*m]=encode(av(i,p),bf);
            for(int j=0;j<n;j++)b[p+j*k]=encode(bv(p,j),bf);
        }
        const float alpha=0.5f,beta=-1.f;
        for(int j=0;j<n;j++)for(int i=0;i<m;i++){
            float sum=0;for(int p=0;p<k;p++)sum+=av(i,p)*bv(p,j);
            c[g+i+j*m]=3.f;ref[g+i+j*m]=alpha*sum+beta*3.f;
        }
        uint16_t *da,*db;float*dc;CHECK(hipMalloc(&da,a.size()*2));CHECK(hipMalloc(&db,b.size()*2));CHECK(hipMalloc(&dc,c.size()*4));
        CHECK(hipMemcpy(da,a.data(),a.size()*2,hipMemcpyHostToDevice));CHECK(hipMemcpy(db,b.data(),b.size()*2,hipMemcpyHostToDevice));CHECK(hipMemcpy(dc,c.data(),c.size()*4,hipMemcpyHostToDevice));
        CHECK(hipblasGemmEx(h,mode?HIPBLAS_OP_T:HIPBLAS_OP_N,HIPBLAS_OP_N,m,n,k,&alpha,da,dtype,lda,db,dtype,k,&beta,dc+g,HIP_R_32F,m,HIPBLAS_COMPUTE_32F,HIPBLAS_GEMM_DEFAULT));
        CHECK(hipDeviceSynchronize()); CHECK(hipMemcpy(c.data(),dc,c.size()*4,hipMemcpyDeviceToHost));
        for(size_t i=0;i<c.size();i++)if(c[i]!=ref[i]){fprintf(stderr,"FAIL index=%zu actual=%g ref=%g\n",i,c[i],ref[i]);return 1;}
        printf("device=%d pci=%s dtype=%s acc=f32 m=%d n=%d k=%d transA=%d outputs=%d guards=%d PASS\n",dev,pci,argv[2],m,n,k,mode,m*n,2*g);
        CHECK(hipFree(da));CHECK(hipFree(db));CHECK(hipFree(dc));
    }
    CHECK(hipblasDestroy(h));puts("RESULT=PASS");return 0;
}
