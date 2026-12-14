#include <cuda_runtime.h>
#include <cmath>
namespace {
__global__ void map16(const double *src, unsigned short *dst, size_t n, double low, double high) {
    const size_t i = size_t(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n)
        return;
    const double value = src[i];
    dst[i] =
        isfinite(value)
            ? static_cast<unsigned short>(round(fmin(1., fmax(0., (value - low) / (high - low))) * 65535.))
            : 0;
}
struct Buffer {
    double *src = nullptr;
    unsigned short *dst = nullptr;
    cudaStream_t stream = nullptr;
    ~Buffer() {
        if (stream)
            cudaStreamSynchronize(stream);
        if (src)
            cudaFree(src);
        if (dst)
            cudaFree(dst);
        if (stream)
            cudaStreamDestroy(stream);
    }
};
} // namespace
extern "C" int ctCudaMap(const double *input, unsigned short *output, size_t n, double low, double high) {
    size_t available = 0, total = 0;
    auto rc = cudaMemGetInfo(&available, &total);
    if (rc != cudaSuccess)
        return rc;
    if (n * 10 > total * 3 / 10 || n * 10 > available / 2)
        return cudaErrorMemoryAllocation;
    Buffer b;
#define CT_CHECK(call)                                                                                       \
    if ((rc = (call)) != cudaSuccess)                                                                        \
    return int(rc)
    CT_CHECK(cudaStreamCreateWithFlags(&b.stream, cudaStreamNonBlocking));
    CT_CHECK(cudaMalloc(&b.src, n * 8));
    CT_CHECK(cudaMalloc(&b.dst, n * 2));
    CT_CHECK(cudaMemcpyAsync(b.src, input, n * 8, cudaMemcpyHostToDevice, b.stream));
    map16<<<unsigned((n + 255) / 256), 256, 0, b.stream>>>(b.src, b.dst, n, low, high);
    CT_CHECK(cudaGetLastError());
    CT_CHECK(cudaMemcpyAsync(output, b.dst, n * 2, cudaMemcpyDeviceToHost, b.stream));
    return cudaStreamSynchronize(b.stream);
#undef CT_CHECK
}
