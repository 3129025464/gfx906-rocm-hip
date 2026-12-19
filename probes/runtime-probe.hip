#include <hip/hip_runtime.h>
#include <hip/hiprtc.h>
#include <hip/hip_cooperative_groups.h>
#include <dlfcn.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>
#include <algorithm>
#include <chrono>
#define H(x) do { hipError_t e=(x); if(e!=hipSuccess) throw std::runtime_error(std::string(#x)+" => "+hipGetErrorName(e)); } while(0)
#define R(x) do { hiprtcResult checked_rtc_status=(x); if(checked_rtc_status!=HIPRTC_SUCCESS) throw std::runtime_error(std::string(#x)+" => "+hiprtcGetErrorString(checked_rtc_status)); } while(0)
constexpr size_t N=262147;
__global__ void transform(const unsigned* a,unsigned* b,size_t n,unsigned salt){size_t i=blockIdx.x*blockDim.x+threadIdx.x;if(i<n)b[i]=a[i]*3u+salt;}
__global__ void increment(unsigned* a,size_t n){size_t i=blockIdx.x*blockDim.x+threadIdx.x;if(i<n)a[i]+=1;}
__global__ void count_atomic(unsigned* p){atomicAdd(p,1u);}
__global__ void coop(unsigned* scratch,unsigned* out){auto grid=cooperative_groups::this_grid();unsigned i=blockIdx.x*blockDim.x+threadIdx.x; scratch[i]=i+17;grid.sync();out[i]=scratch[(i+blockDim.x)%(gridDim.x*blockDim.x)];grid.sync();}
__global__ void read_tex(hipTextureObject_t tex,float* out,int w,int h){int x=blockIdx.x*blockDim.x+threadIdx.x;int y=blockIdx.y*blockDim.y+threadIdx.y;if(x<w&&y<h)out[y*w+x]=tex2D<float>(tex,x+0.5f,y+0.5f);}
void verify(const std::vector<unsigned>& a,const std::vector<unsigned>& b,unsigned salt){size_t bad=0;for(size_t i=0;i<a.size();++i)bad+=b[i]!=a[i]*3u+salt;if(bad)throw std::runtime_error("value_mismatches="+std::to_string(bad));}
void transform_case(const std::string& test){
 std::vector<unsigned>a(N),b(N);for(size_t i=0;i<N;++i)a[i]=unsigned(i)^0x12345;
 unsigned *da=nullptr,*db=nullptr;hipStream_t s1{},s2{};H(hipStreamCreateWithFlags(&s1,hipStreamNonBlocking));H(hipStreamCreateWithFlags(&s2,hipStreamNonBlocking));
 if(test=="mempool"){H(hipMallocAsync((void**)&da,N*4,s1));H(hipMallocAsync((void**)&db,N*4,s1));}else{H(hipMalloc(&da,N*4));H(hipMalloc(&db,N*4));}
 H(hipMemcpyAsync(da,a.data(),N*4,hipMemcpyHostToDevice,s1));
 if(test=="streams"){
  hipEvent_t ready,done;H(hipEventCreate(&ready));H(hipEventCreate(&done));H(hipEventRecord(ready,s1));H(hipStreamWaitEvent(s2,ready,0));
  hipLaunchKernelGGL(transform,dim3((N+255)/256),dim3(256),0,s2,da,db,N,19u);H(hipGetLastError());H(hipEventRecord(done,s2));H(hipStreamWaitEvent(s1,done,0));H(hipMemcpyAsync(b.data(),db,N*4,hipMemcpyDeviceToHost,s1));H(hipStreamSynchronize(s1));verify(a,b,19);H(hipEventSynchronize(done));H(hipEventDestroy(ready));H(hipEventDestroy(done));
 }else if(test=="graph"){
  H(hipStreamSynchronize(s1));H(hipStreamBeginCapture(s1,hipStreamCaptureModeGlobal));hipLaunchKernelGGL(transform,dim3((N+255)/256),dim3(256),0,s1,da,db,N,23u);H(hipGetLastError());hipGraph_t g;H(hipStreamEndCapture(s1,&g));hipGraphExec_t ge;H(hipGraphInstantiate(&ge,g,nullptr,nullptr,0));
  for(unsigned round=0;round<5;++round){for(size_t i=0;i<N;++i)a[i]=unsigned(i)^round;H(hipMemcpyAsync(da,a.data(),N*4,hipMemcpyHostToDevice,s1));H(hipGraphLaunch(ge,s1));H(hipMemcpyAsync(b.data(),db,N*4,hipMemcpyDeviceToHost,s1));H(hipStreamSynchronize(s1));verify(a,b,23);}H(hipGraphExecDestroy(ge));H(hipGraphDestroy(g));
 }else{
  int rounds=test=="stress"?1000:1;for(int r=0;r<rounds;++r){hipLaunchKernelGGL(transform,dim3((N+255)/256),dim3(256),0,s1,da,db,N,unsigned(r));H(hipGetLastError());if(r%100==0||r==rounds-1){H(hipMemcpyAsync(b.data(),db,N*4,hipMemcpyDeviceToHost,s1));H(hipStreamSynchronize(s1));verify(a,b,r);}}printf("rounds=%d words=%zu\n",rounds,N);
 }
 if(test=="mempool"){H(hipFreeAsync(da,s1));H(hipFreeAsync(db,s1));H(hipStreamSynchronize(s1));}else{H(hipFree(da));H(hipFree(db));}H(hipStreamDestroy(s1));H(hipStreamDestroy(s2));
}
void host_case(const std::string&t){unsigned *p=nullptr,*mapped=nullptr;if(t=="host-register"){if(posix_memalign((void**)&p,4096,N*4+4096))throw std::runtime_error("posix_memalign");H(hipHostRegister(p,N*4,hipHostRegisterMapped));}else H(hipHostMalloc(&p,N*4,hipHostMallocMapped));for(size_t i=0;i<N;++i)p[i]=i;H(hipHostGetDevicePointer((void**)&mapped,p,0));hipLaunchKernelGGL(increment,dim3((N+255)/256),dim3(256),0,0,mapped,N);H(hipGetLastError());H(hipDeviceSynchronize());for(size_t i=0;i<N;++i)if(p[i]!=i+1)throw std::runtime_error("mapped_host_mismatch");if(t=="host-register"){H(hipHostUnregister(p));free(p);}else H(hipHostFree(p));}
void managed_case(){unsigned*p;H(hipMallocManaged(&p,N*4));for(size_t i=0;i<N;++i)p[i]=i;int d;H(hipGetDevice(&d));H(hipMemPrefetchAsync(p,N*4,d,0));hipLaunchKernelGGL(increment,dim3((N+255)/256),dim3(256),0,0,p,N);H(hipGetLastError());H(hipDeviceSynchronize());H(hipMemPrefetchAsync(p,N*4,hipCpuDeviceId,0));H(hipDeviceSynchronize());for(size_t i=0;i<N;++i)if(p[i]!=i+1)throw std::runtime_error("managed_mismatch");H(hipFree(p));}
void pitched_case(){constexpr int w=137,h=71;std::vector<unsigned>a(w*h),b(w*h);for(int i=0;i<w*h;++i)a[i]=i*7;unsigned*p;size_t pitch;H(hipMallocPitch((void**)&p,&pitch,w*4,h));H(hipMemcpy2D(p,pitch,a.data(),w*4,w*4,h,hipMemcpyHostToDevice));H(hipMemcpy2D(b.data(),w*4,p,pitch,w*4,h,hipMemcpyDeviceToHost));if(a!=b)throw std::runtime_error("pitched_copy_mismatch");H(hipMemset2D(p,pitch,0,w*4,h));H(hipMemcpy2D(b.data(),w*4,p,pitch,w*4,h,hipMemcpyDeviceToHost));if(std::any_of(b.begin(),b.end(),[](unsigned x){return x!=0;}))throw std::runtime_error("pitched_memset_mismatch");H(hipFree(p));}
void rtc_case(){const char*src="extern \"C\" __global__ void rtc_increment(unsigned* p) { unsigned i=blockIdx.x*blockDim.x+threadIdx.x; if(i<1024)p[i]=i*5+3;}";hiprtcProgram p;R(hiprtcCreateProgram(&p,src,"probe.hip",0,nullptr,nullptr));const char*opts[]={"--gpu-architecture=gfx906"};puts("rtc_stage=compile");auto e=hiprtcCompileProgram(p,1,opts);printf("rtc_compile_status=%d\n",int(e));size_t logn=0;R(hiprtcGetProgramLogSize(p,&logn));if(logn>1){std::vector<char>log(logn);R(hiprtcGetProgramLog(p,log.data()));printf("rtc_log=%s\n",log.data());}R(e);size_t n;R(hiprtcGetCodeSize(p,&n));std::vector<char>code(n);R(hiprtcGetCode(p,code.data()));puts("rtc_stage=module_load");hipModule_t mod;hipFunction_t f;H(hipModuleLoadData(&mod,code.data()));H(hipModuleGetFunction(&f,mod,"rtc_increment"));unsigned*dev;H(hipMalloc(&dev,4096));void*args[]={&dev};H(hipModuleLaunchKernel(f,4,1,1,256,1,1,0,nullptr,args,nullptr));H(hipDeviceSynchronize());std::vector<unsigned>out(1024);H(hipMemcpy(out.data(),dev,4096,hipMemcpyDeviceToHost));for(unsigned i=0;i<1024;++i)if(out[i]!=i*5+3)throw std::runtime_error("rtc_module_mismatch");H(hipFree(dev));H(hipModuleUnload(mod));R(hiprtcDestroyProgram(&p));}
void coop_case(bool module){unsigned *a,*b;constexpr unsigned n=256;H(hipMalloc(&a,n*4));H(hipMalloc(&b,n*4));void*args[]={&a,&b};if(module){hipFunction_t f;H(hipGetFuncBySymbol(&f,(const void*)coop));H(hipModuleLaunchCooperativeKernel(f,4,1,1,64,1,1,0,0,args));}else H(hipLaunchCooperativeKernel((void*)coop,dim3(4),dim3(64),args,0,0));H(hipDeviceSynchronize());std::vector<unsigned>out(n);H(hipMemcpy(out.data(),b,n*4,hipMemcpyDeviceToHost));for(unsigned i=0;i<n;++i)if(out[i]!=(i+64)%n+17)throw std::runtime_error("cooperative_grid_sync_mismatch");H(hipFree(a));H(hipFree(b));}
void texture_case(){int w=37,h=19;std::vector<float>a(w*h),b(w*h);for(int i=0;i<w*h;++i)a[i]=float(i);hipChannelFormatDesc desc=hipCreateChannelDesc<float>();hipArray_t array;H(hipMallocArray(&array,&desc,w,h));H(hipMemcpy2DToArray(array,0,0,a.data(),w*4,w*4,h,hipMemcpyHostToDevice));hipResourceDesc r{};r.resType=hipResourceTypeArray;r.res.array.array=array;hipTextureDesc t{};t.addressMode[0]=hipAddressModeClamp;t.addressMode[1]=hipAddressModeClamp;t.filterMode=hipFilterModePoint;t.readMode=hipReadModeElementType;hipTextureObject_t tex;H(hipCreateTextureObject(&tex,&r,&t,nullptr));float*out;H(hipMalloc(&out,w*h*4));hipLaunchKernelGGL(read_tex,dim3((w+7)/8,(h+7)/8),dim3(8,8),0,0,tex,out,w,h);H(hipGetLastError());H(hipDeviceSynchronize());H(hipMemcpy(b.data(),out,w*h*4,hipMemcpyDeviceToHost));if(a!=b)throw std::runtime_error("texture_mismatch");H(hipFree(out));H(hipDestroyTextureObject(tex));H(hipFreeArray(array));}
int main(int argc,char**argv){setvbuf(stdout,nullptr,_IONBF,0);if(argc!=3)return 64;int dev=atoi(argv[1]);std::string t=argv[2];try{int count=0;H(hipGetDeviceCount(&count));H(hipSetDevice(dev));hipDeviceProp_t p;H(hipGetDeviceProperties(&p,dev));char pci[64];H(hipDeviceGetPCIBusId(pci,sizeof pci,dev));Dl_info info{};dladdr((void*)hipGetDeviceCount,&info);int v=0;H(hipRuntimeGetVersion(&v));printf("device=%d pci=%s arch=%s wave=%d memory=%zu runtime=%d library=%s test=%s\n",dev,pci,p.gcnArchName,p.warpSize,p.totalGlobalMem,v,info.dli_fname,t.c_str());
 if(strncmp(p.gcnArchName,"gfx906",6))throw std::runtime_error("unexpected_arch");
 if(t=="basic"||t=="streams"||t=="graph"||t=="mempool"||t=="stress")transform_case(t);
 else if(t=="host-register"||t=="host-mapped")host_case(t);
 else if(t=="managed")managed_case();else if(t=="pitched")pitched_case();else if(t=="rtc")rtc_case();
 else if(t=="coop"||t=="coop-module"){int cap;H(hipDeviceGetAttribute(&cap,hipDeviceAttributeCooperativeLaunch,dev));printf("cooperative_capability=%d\n",cap);if(!cap){puts("RESULT=UNSUPPORTED");return 77;}coop_case(t=="coop-module");}
 else if(t=="texture")texture_case();
 else if(t=="atomic"){unsigned*p;H(hipMalloc(&p,4));H(hipMemset(p,0,4));hipLaunchKernelGGL(count_atomic,dim3(257),dim3(256),0,0,p);H(hipGetLastError());H(hipDeviceSynchronize());unsigned out;H(hipMemcpy(&out,p,4,hipMemcpyDeviceToHost));if(out!=257*256)throw std::runtime_error("atomic_mismatch");H(hipFree(p));}
 else throw std::runtime_error("unknown_test");puts("RESULT=PASS");return 0;
 }catch(const std::exception&e){fprintf(stderr,"RESULT=FAIL %s\n",e.what());return 1;}}
