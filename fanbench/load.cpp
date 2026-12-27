#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>
#include <cmath>
#include <cstdlib>
#ifdef GPU
#include <cuda_runtime.h>
#include <cublas_v2.h>
#define CHECK(x) do { if ((x)!=0) {fprintf(stderr,"error: %s\n",#x); exit(2);} } while(0)
#endif
using Clock = std::chrono::steady_clock;
std::atomic<unsigned long long> count{0};
#ifndef GPU
void worker(int j) {
    alignas(64) float x[1024];
    for (int i=0;i<1024;++i) x[i]=(i+j)*.001f;
    for (;;) {
        for(int k=0;k<4096;k++) {
            #pragma omp simd
            for(int i=0;i<1024;i++) x[i]=x[i]*.999999f+.000001f;
        }
        asm volatile("" : "+m"(x));
        count+=1;
    }
}
#else
void gpu() {
    CHECK(cudaSetDeviceFlags(cudaDeviceScheduleBlockingSync));
    cublasHandle_t h;
    CHECK(cublasCreate(&h));
    const int n=4096;
    float *a,*b,*c,one=1,zero=0;
    const size_t bytes=n*n*sizeof(float);
    std::vector<float> host(n*n);
    for(int i=0;i<n*n;i++) host[i]=float((i*17u+unsigned(i/4096)*31u)%127)/128;
    CHECK(cudaMalloc(&a,bytes)); CHECK(cudaMalloc(&b,bytes)); CHECK(cudaMalloc(&c,bytes));
    CHECK(cudaMemcpy(a,host.data(),bytes,cudaMemcpyHostToDevice));
    float expected=0;
    for(int k=0;k<n;k++) expected+=host[n*k]*host[k];
    for (;;) {
        for(int i=0;i<4;i++) {
            CHECK(cudaMemcpyAsync(b,a,bytes,cudaMemcpyDeviceToDevice));
            CHECK(cublasSgemm(h,CUBLAS_OP_N,CUBLAS_OP_N,n,n,n,&one,a,n,b,n,&zero,c,n));
        }
        float got;
        CHECK(cudaMemcpy(&got,c,sizeof(float),cudaMemcpyDeviceToHost));
        if (!(fabs(got-expected)<0.1)) {fprintf(stderr,"SGEMM mismatch %f vs %f\n",got,expected); exit(3);}
        count+=4;
    }
}
#endif
int main() {
#ifdef GPU
    std::thread(gpu).detach();
    double work=2.*4096*4096*4096/1e9;
#else
    for(int j=0;j<16;j++) std::thread(worker,j).detach();
    double work=2.*4096*1024/1e9;
#endif
    auto start=Clock::now();
    while(true) {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        auto t=Clock::now();
        printf("%.6f %.6f\n",std::chrono::duration<double>(t.time_since_epoch()).count(),count.exchange(0)*work/std::chrono::duration<double>(t-start).count());
        fflush(stdout); start=t;
    }
}
