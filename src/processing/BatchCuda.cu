#include "processing/BatchCuda.h"

#include <cuda_runtime.h>
#include <cufft.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <mutex>
#include <vector>

namespace ct::proc::cuda {
namespace {

constexpr double kPi = 3.14159265358979323846;

__device__ __forceinline__ int reflect101(int p, int len) {
    if (len <= 1) return 0;
    while (p < 0 || p >= len) {
        if (p < 0) p = -p;
        if (p >= len) p = 2 * len - 2 - p;
    }
    return p;
}

std::mutex &vramAllocMutex() {
    static std::mutex m;
    return m;
}

bool checkVramBudgetUnlocked(std::size_t neededBytes) noexcept {
    std::size_t avail = 0, total = 0;
    if (cudaMemGetInfo(&avail, &total) != cudaSuccess || total == 0) return false;
    const std::size_t cap60 = (total / 10) * 6;
    const std::size_t used = (total > avail) ? (total - avail) : 0;
    if (used + neededBytes > cap60) return false;
    if (neededBytes > (avail * 4) / 5) return false;
    return true;
}

cudaError_t checkedCudaMalloc(void **ptr, std::size_t bytes) noexcept {
    std::lock_guard<std::mutex> lock(vramAllocMutex());
    if (!checkVramBudgetUnlocked(bytes)) return cudaErrorMemoryAllocation;
    return cudaMalloc(ptr, bytes);
}

// ============================================================================
// Type conversion & ROI kernels
// ============================================================================

__global__ void kF64ToF32(const double *src, float *dst, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) dst[i] = static_cast<float>(src[i]);
}

__global__ void kF32ToF64(const float *src, double *dst, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) dst[i] = static_cast<double>(src[i]);
}

template <typename T>
__global__ void kCrop2D(const T *src, int srcW, T *dst, int x0, int y0, int dstW, int dstH) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x < dstW && y < dstH) {
        dst[static_cast<std::size_t>(y) * dstW + x] =
            src[static_cast<std::size_t>(y + y0) * srcW + (x + x0)];
    }
}

// ============================================================================
// Double-precision finite min/max/count block reduction
// ============================================================================

struct BlockRange {
    double lo;
    double hi;
    unsigned long long finite;
    unsigned long long invalid;
};

__global__ void kRangeReduceF64(const double *src, std::size_t n, BlockRange *out) {
    __shared__ double sLo[256];
    __shared__ double sHi[256];
    __shared__ unsigned long long sFin[256];
    __shared__ unsigned long long sInv[256];

    const unsigned int tid = threadIdx.x;
    std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + tid;
    const std::size_t stride = static_cast<std::size_t>(gridDim.x) * blockDim.x;

    double lo = __longlong_as_double(0x7ff0000000000000LL);
    double hi = -__longlong_as_double(0x7ff0000000000000LL);
    unsigned long long fin = 0;
    unsigned long long inv = 0;

    while (i < n) {
        const double v = src[i];
        if (isfinite(v)) {
            if (v < lo) lo = v;
            if (v > hi) hi = v;
            ++fin;
        } else {
            ++inv;
        }
        i += stride;
    }

    sLo[tid] = lo;
    sHi[tid] = hi;
    sFin[tid] = fin;
    sInv[tid] = inv;
    __syncthreads();

    for (unsigned int s = 128; s > 0; s >>= 1) {
        if (tid < s) {
            if (sFin[tid + s] > 0) {
                if (sFin[tid] == 0 || sLo[tid + s] < sLo[tid]) sLo[tid] = sLo[tid + s];
                if (sFin[tid] == 0 || sHi[tid + s] > sHi[tid]) sHi[tid] = sHi[tid + s];
            }
            sFin[tid] += sFin[tid + s];
            sInv[tid] += sInv[tid + s];
        }
        __syncthreads();
    }

    if (tid == 0) {
        out[blockIdx.x] = {sLo[0], sHi[0], sFin[0], sInv[0]};
    }
}

// ============================================================================
// Bit-depth linear mapping / round+clamp kernel (all 9 target formats)
// ============================================================================

__global__ void kMapOutputF64(const double *src,
                              std::size_t n,
                              int targetType,
                              int bytesPerSample,
                              double typeMin,
                              double typeMax,
                              int mapped,
                              double low,
                              double high,
                              unsigned char *dstBytes,
                              unsigned long long *clippedCounter) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;

    double v = src[i];
    unsigned int u = 0;
    unsigned int clipped = 0;

    if (targetType == 3) { // Float32
        float fv = static_cast<float>(v);
        memcpy(&u, &fv, sizeof(float));
    } else {
        if (!isfinite(v)) {
            v = 0.0;
        } else if (mapped != 0) {
            if (v < low || v > high) clipped = 1;
            if (high > low) {
                double norm = (v - low) / (high - low);
                norm = fmin(1.0, fmax(0.0, norm));
                v = typeMin + norm * (typeMax - typeMin);
            } else {
                v = 0.0;
            }
        } else {
            if (v < typeMin || v > typeMax) clipped = 1;
        }
        const double clamped = fmin(typeMax, fmax(typeMin, v));
        const long long rounded = static_cast<long long>(round(clamped));
        u = static_cast<unsigned int>(rounded);
    }

    unsigned char *outPtr = dstBytes + i * static_cast<std::size_t>(bytesPerSample);
    for (int k = 0; k < bytesPerSample; ++k) {
        outPtr[k] = static_cast<unsigned char>((u >> (k * 8)) & 0xFFu);
    }
    if (clipped && clippedCounter) {
        atomicAdd(clippedCounter, 1ULL);
    }
}

__global__ void kMapU16Legacy(const double *src, unsigned short *dst, std::size_t n, double low, double high) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const double value = src[i];
    const double span = high - low;
    const double norm = (span > 0.0) ? fmin(1.0, fmax(0.0, (value - low) / span)) : 0.0;
    dst[i] = isfinite(value) ? static_cast<unsigned short>(round(norm * 65535.0)) : 0;
}

// ============================================================================
// Calibration (Dark / Flat / Scatter / Defect 3x3 Median)
// ============================================================================

__global__ void kCalibrateLinear(float *img,
                                 const float *dark,
                                 const float *gain,
                                 float scatterOffset,
                                 int clampNonNegative,
                                 std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;
    float v = img[i];
    if (dark) v -= dark[i];
    v -= scatterOffset;
    if (gain) v *= gain[i];
    if (clampNonNegative && v < 0.0f) v = 0.0f;
    img[i] = v;
}

__global__ void kDefectRepair(const float *src, float *dst, const unsigned char *mask, int w, int h) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const std::size_t idx = static_cast<std::size_t>(y) * w + x;
    if (!mask[idx]) {
        dst[idx] = src[idx];
        return;
    }
    float vals[8];
    int cnt = 0;
    for (int dy = -1; dy <= 1; ++dy) {
        for (int dx = -1; dx <= 1; ++dx) {
            if (dx == 0 && dy == 0) continue;
            const int nx = reflect101(x + dx, w);
            const int ny = reflect101(y + dy, h);
            const std::size_t nidx = static_cast<std::size_t>(ny) * w + nx;
            if (!mask[nidx]) {
                vals[cnt++] = src[nidx];
            }
        }
    }
    if (cnt == 0) {
        dst[idx] = src[idx];
        return;
    }
    // Insertion sort up to 8 neighbors
    for (int i = 1; i < cnt; ++i) {
        float key = vals[i];
        int j = i - 1;
        while (j >= 0 && vals[j] > key) {
            vals[j + 1] = vals[j];
            --j;
        }
        vals[j + 1] = key;
    }
    dst[idx] = (cnt % 2 == 1) ? vals[cnt / 2] : 0.5f * (vals[cnt / 2 - 1] + vals[cnt / 2]);
}

// ============================================================================
// Separable 1D Convolution (Box & Gaussian) with exact reflect-101 border
// ============================================================================

__global__ void kConv1DH(const float *src, float *dst, int w, int h, const float *kernel, int radius) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const float *row = src + static_cast<std::size_t>(y) * w;
    double acc = 0.0;
    for (int k = -radius; k <= radius; ++k) {
        const int sx = reflect101(x + k, w);
        acc += static_cast<double>(row[sx]) * static_cast<double>(kernel[k + radius]);
    }
    dst[static_cast<std::size_t>(y) * w + x] = static_cast<float>(acc);
}

__global__ void kConv1DV(const float *src, float *dst, int w, int h, const float *kernel, int radius) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    double acc = 0.0;
    for (int k = -radius; k <= radius; ++k) {
        const int sy = reflect101(y + k, h);
        acc += static_cast<double>(src[static_cast<std::size_t>(sy) * w + x]) *
               static_cast<double>(kernel[k + radius]);
    }
    dst[static_cast<std::size_t>(y) * w + x] = static_cast<float>(acc);
}

// ============================================================================
// Bilateral Filter
// ============================================================================

__global__ void kBilateralF32(const float *src,
                              float *dst,
                              int w,
                              int h,
                              int radius,
                              double inv2SigmaSpace2,
                              double inv2SigmaColor2) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    const double center = static_cast<double>(src[static_cast<std::size_t>(y) * w + x]);
    if (!isfinite(center)) {
        dst[static_cast<std::size_t>(y) * w + x] = static_cast<float>(center);
        return;
    }
    double sumW = 0.0;
    double sumV = 0.0;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int sy = reflect101(y + dy, h);
        const float *row = src + static_cast<std::size_t>(sy) * w;
        const double dy2 = static_cast<double>(dy * dy);
        for (int dx = -radius; dx <= radius; ++dx) {
            const int sx = reflect101(x + dx, w);
            const double val = static_cast<double>(row[sx]);
            if (!isfinite(val)) continue;
            const double dSpace = dy2 + static_cast<double>(dx * dx);
            const double dColor = val - center;
            const double wgt = exp(-(dSpace * inv2SigmaSpace2 + dColor * dColor * inv2SigmaColor2));
            sumW += wgt;
            sumV += wgt * val;
        }
    }
    dst[static_cast<std::size_t>(y) * w + x] = static_cast<float>(sumW > 0.0 ? (sumV / sumW) : center);
}

// ============================================================================
// Morphology (Erode / Dilate / Subtract)
// ============================================================================

__global__ void kMorphStepF32(const float *src, float *dst, int w, int h, int radius, int shape, int isDilate) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= w || y >= h) return;
    float best = isDilate ? -3.402823466e38f : 3.402823466e38f;
    const int r2 = radius * radius;
    for (int dy = -radius; dy <= radius; ++dy) {
        const int sy = reflect101(y + dy, h);
        const float *row = src + static_cast<std::size_t>(sy) * w;
        for (int dx = -radius; dx <= radius; ++dx) {
            if (shape == 1 && (dx * dx + dy * dy > r2)) continue;
            if (shape == 2 && dx != 0 && dy != 0) continue;
            const int sx = reflect101(x + dx, w);
            const float v = row[sx];
            if (isDilate) {
                if (v > best) best = v;
            } else {
                if (v < best) best = v;
            }
        }
    }
    dst[static_cast<std::size_t>(y) * w + x] = best;
}

__global__ void kSubF32(const float *a, const float *b, float *dst, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) dst[i] = a[i] - b[i];
}

// ============================================================================
// Enhancement (Invert / USM / Background Subtract / Multiscale)
// ============================================================================

__global__ void kInvertF32(float *buf, float maxVal, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) buf[i] = maxVal - buf[i];
}

__global__ void kUsmCombineF32(const float *orig,
                               const float *blur,
                               float *dst,
                               float amount,
                               float threshold,
                               std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float diff = orig[i] - blur[i];
    dst[i] = (fabsf(diff) >= threshold) ? (orig[i] + amount * diff) : orig[i];
}

__global__ void kBgSubCombineF32(const float *orig, const float *bg, float *dst, float strength, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) dst[i] = orig[i] - strength * bg[i];
}

__global__ void kMultiscaleCombineF32(const float *orig,
                                      const float *fineBlur,
                                      const float *coarseBlur,
                                      float *dst,
                                      float fineGain,
                                      float coarseGain,
                                      std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const float fineDetail = orig[i] - fineBlur[i];
    const float midDetail = fineBlur[i] - coarseBlur[i];
    dst[i] = coarseBlur[i] + coarseGain * midDetail + fineGain * fineDetail;
}

// ============================================================================
// 2D Frequency-Domain Filtering & Deconvolution (cuFFT R2C / C2R)
// ============================================================================

__global__ void kApplyFreqMaskR2C(cufftComplex *spec,
                                  int w,
                                  int h,
                                  int specW,
                                  FftFilterParams p) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= specW || y >= h) return;

    const double u = static_cast<double>(x) / static_cast<double>(w);
    const int sy = (y <= h / 2) ? y : (y - h);
    const double v = static_cast<double>(sy) / static_cast<double>(h);
    const double d = hypot(u, v) * 2.0; // normalized Nyquist = 1.0

    auto responseLow = [&](double dist, double cutoff) -> double {
        const double c = fmax(1e-6, cutoff);
        if (p.profile == 0) return dist <= c ? 1.0 : 0.0;
        if (p.profile == 1) return 1.0 / (1.0 + pow(dist / c, 2.0 * static_cast<double>(p.order)));
        return exp(-(dist * dist) / (2.0 * c * c));
    };

    double hVal = 1.0;
    if (p.mode == 0) { // Lowpass uses cutoffLow (d0Norm)
        hVal = responseLow(d, p.cutoffLow);
    } else if (p.mode == 1) { // Highpass uses cutoffLow (d0Norm)
        hVal = 1.0 - responseLow(d, p.cutoffLow);
    } else if (p.mode == 2) { // Bandpass: d0Norm .. d1Norm
        hVal = responseLow(d, p.cutoffHigh) * (1.0 - responseLow(d, p.cutoffLow));
    } else if (p.mode == 3) { // Bandstop: outside d0Norm .. d1Norm
        hVal = 1.0 - responseLow(d, p.cutoffHigh) * (1.0 - responseLow(d, p.cutoffLow));
    } else if (p.mode == 4) { // Notch (conjugate-symmetric pair; no-op when center is (0,0))
        if (fabs(p.notchU) > 1e-9 || fabs(p.notchV) > 1e-9) {
            const double d1 = hypot(u - p.notchU, v - p.notchV) * 2.0;
            const double d2 = hypot(u + p.notchU, v + p.notchV) * 2.0;
            const double n1 = 1.0 - responseLow(d1, p.notchRadius);
            const double n2 = 1.0 - responseLow(d2, p.notchRadius);
            hVal = n1 * n2;
        }
    }
    if (x == 0 && y == 0 && p.preserveDc) {
        hVal = 1.0;
    }

    const std::size_t idx = static_cast<std::size_t>(y) * specW + x;
    spec[idx].x = static_cast<float>(static_cast<double>(spec[idx].x) * hVal);
    spec[idx].y = static_cast<float>(static_cast<double>(spec[idx].y) * hVal);
}

__global__ void kScaleF32(float *buf, float scale, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) buf[i] *= scale;
}

__global__ void kApplyWienerGaussianR2C(cufftComplex *spec,
                                        int w,
                                        int h,
                                        int specW,
                                        double sigma,
                                        double nsr) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= specW || y >= h) return;

    const double fx = static_cast<double>(x) / static_cast<double>(w);
    const int sy = (y <= h / 2) ? y : (y - h);
    const double fy = static_cast<double>(sy) / static_cast<double>(h);
    const double omega2 = 4.0 * kPi * kPi * (fx * fx + fy * fy);
    const double H = exp(-0.5 * sigma * sigma * omega2);
    const double W = H / (H * H + fmax(1e-12, nsr));
    const double norm = W / static_cast<double>(static_cast<std::size_t>(w) * h);

    const std::size_t idx = static_cast<std::size_t>(y) * specW + x;
    spec[idx].x = static_cast<float>(static_cast<double>(spec[idx].x) * norm);
    spec[idx].y = static_cast<float>(static_cast<double>(spec[idx].y) * norm);
}

__global__ void kApplyGaussianPsfR2C(cufftComplex *spec, int w, int h, int specW, double sigma) {
    const int x = blockIdx.x * blockDim.x + threadIdx.x;
    const int y = blockIdx.y * blockDim.y + threadIdx.y;
    if (x >= specW || y >= h) return;
    const double fx = static_cast<double>(x) / static_cast<double>(w);
    const int sy = (y <= h / 2) ? y : (y - h);
    const double fy = static_cast<double>(sy) / static_cast<double>(h);
    const double omega2 = 4.0 * kPi * kPi * (fx * fx + fy * fy);
    const double H = exp(-0.5 * sigma * sigma * omega2) / static_cast<double>(static_cast<std::size_t>(w) * h);
    const std::size_t idx = static_cast<std::size_t>(y) * specW + x;
    spec[idx].x = static_cast<float>(static_cast<double>(spec[idx].x) * H);
    spec[idx].y = static_cast<float>(static_cast<double>(spec[idx].y) * H);
}

__global__ void kRlRatioF32(const float *obs, const float *convEst, float *ratio, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) {
        const float denom = fmaxf(convEst[i], 1e-6f);
        ratio[i] = fmaxf(obs[i], 0.0f) / denom;
    }
}

__global__ void kRlUpdateF32(float *est, const float *corr, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) {
        est[i] = fmaxf(0.0f, est[i] * corr[i]);
    }
}

// ============================================================================
// Multi-Frame Accumulation Kernels (Double Precision in VRAM)
// ============================================================================

__global__ void kAccumAddF64(double *acc, const double *frame, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) acc[i] += frame[i];
}

__global__ void kAccumScaleF64(double *acc, double scale, std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i < n) acc[i] *= scale;
}

__global__ void kRecursiveUpdateF64(double *state,
                                    const double *frame,
                                    double alpha,
                                    int adaptive,
                                    double thresh,
                                    double boost,
                                    std::size_t n) {
    const std::size_t i = static_cast<std::size_t>(blockIdx.x) * blockDim.x + threadIdx.x;
    if (i >= n) return;
    const double prev = state[i];
    const double cur = frame[i];
    double effAlpha = alpha;
    if (adaptive != 0 && thresh > 0.0) {
        const double diff = fabs(cur - prev);
        if (diff > thresh) {
            effAlpha = fmin(1.0, alpha * boost);
        }
    }
    state[i] = prev + effAlpha * (cur - prev);
}

std::vector<float> makeGaussianKernel1D(int radius, float sigma) {
    const int r = std::max(1, radius);
    const double s = std::max(0.1, static_cast<double>(sigma));
    std::vector<float> k(static_cast<std::size_t>(2 * r + 1));
    double sum = 0.0;
    for (int i = -r; i <= r; ++i) {
        const double v = std::exp(-static_cast<double>(i * i) / (2.0 * s * s));
        k[static_cast<std::size_t>(i + r)] = static_cast<float>(v);
        sum += v;
    }
    for (float &v : k) v = static_cast<float>(static_cast<double>(v) / sum);
    return k;
}

int runSeparable1D(cudaStream_t stream,
                   const float *dIn,
                   float *dTmp,
                   float *dOut,
                   int w,
                   int h,
                   const std::vector<float> &kernelHost) {
    const int radius = static_cast<int>(kernelHost.size()) / 2;
    float *dKernel = nullptr;
    cudaError_t rc = cudaMalloc(&dKernel, kernelHost.size() * sizeof(float));
    if (rc != cudaSuccess) return static_cast<int>(rc);
    rc = cudaMemcpyAsync(dKernel, kernelHost.data(), kernelHost.size() * sizeof(float),
                         cudaMemcpyHostToDevice, stream);
    if (rc == cudaSuccess) {
        const dim3 block(16, 16);
        const dim3 grid((w + 15) / 16, (h + 15) / 16);
        kConv1DH<<<grid, block, 0, stream>>>(dIn, dTmp, w, h, dKernel, radius);
        rc = cudaGetLastError();
        if (rc == cudaSuccess) {
            kConv1DV<<<grid, block, 0, stream>>>(dTmp, dOut, w, h, dKernel, radius);
            rc = cudaGetLastError();
        }
    }
    const cudaError_t syncRc = cudaStreamSynchronize(stream);
    if (rc == cudaSuccess) rc = syncRc;
    cudaFree(dKernel);
    return static_cast<int>(rc);
}

} // namespace

// ============================================================================
// Device Info
// ============================================================================

bool queryDeviceInfo(DeviceInfo *out) noexcept {
    if (!out) return false;
    *out = DeviceInfo{};
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) return false;
    cudaDeviceProp prop{};
    if (cudaGetDeviceProperties(&prop, 0) != cudaSuccess) return false;
    std::size_t avail = 0, total = 0;
    if (cudaMemGetInfo(&avail, &total) != cudaSuccess) return false;
    out->available = true;
    std::strncpy(out->name, prop.name, sizeof(out->name) - 1);
    out->name[sizeof(out->name) - 1] = '\0';
    out->totalVramBytes = static_cast<std::uint64_t>(total);
    out->freeVramBytes = static_cast<std::uint64_t>(avail);
    const std::uint64_t cap60 = (out->totalVramBytes / 10ULL) * 6ULL;
    out->budgetVramBytes = std::min(cap60, (out->freeVramBytes * 4ULL) / 5ULL);
    out->computeMajor = prop.major;
    out->computeMinor = prop.minor;
    return true;
}

// ============================================================================
// ResidentSession
// ============================================================================

ResidentSession::ResidentSession() noexcept = default;

ResidentSession::~ResidentSession() noexcept {
    releaseDeviceBuffers();
    if (stream_) {
        auto s = static_cast<cudaStream_t>(stream_);
        cudaStreamSynchronize(s);
        cudaStreamDestroy(s);
        stream_ = nullptr;
    }
}

void ResidentSession::releaseDeviceBuffers() noexcept {
    if (stream_) cudaStreamSynchronize(static_cast<cudaStream_t>(stream_));
    if (dBufA_) { cudaFree(dBufA_); dBufA_ = nullptr; capA_ = 0; }
    if (dBufB_) { cudaFree(dBufB_); dBufB_ = nullptr; capB_ = 0; }
    if (dAux_)  { cudaFree(dAux_);  dAux_  = nullptr; capAux_ = 0; }
}

int ResidentSession::ensureCapacityBytes(std::size_t bytes) noexcept {
    if (!stream_) {
        cudaStream_t s = nullptr;
        const cudaError_t rc = cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking);
        if (rc != cudaSuccess) return static_cast<int>(rc);
        stream_ = s;
    }
    if (capA_ >= bytes && capB_ >= bytes) return 0;
    if (capA_ < bytes) {
        if (dBufA_) cudaFree(dBufA_);
        dBufA_ = nullptr;
        capA_ = 0;
        const cudaError_t rc = checkedCudaMalloc(&dBufA_, bytes);
        if (rc != cudaSuccess) return static_cast<int>(rc);
        capA_ = bytes;
    }
    return ensureBufBCapacityBytes(bytes);
}

int ResidentSession::ensureBufBCapacityBytes(std::size_t bytes) noexcept {
    if (capB_ >= bytes) return 0;
    if (dBufB_) cudaFree(dBufB_);
    dBufB_ = nullptr;
    capB_ = 0;
    const cudaError_t rc = checkedCudaMalloc(&dBufB_, bytes);
    if (rc != cudaSuccess) return static_cast<int>(rc);
    capB_ = bytes;
    return 0;
}

int ResidentSession::ensureAuxCapacityBytes(std::size_t bytes) noexcept {
    if (capAux_ >= bytes) return 0;
    if (dAux_) cudaFree(dAux_);
    dAux_ = nullptr;
    capAux_ = 0;
    const cudaError_t rc = checkedCudaMalloc(&dAux_, bytes);
    if (rc != cudaSuccess) return static_cast<int>(rc);
    capAux_ = bytes;
    return 0;
}

int ResidentSession::uploadF64(const double *hostSrc, int width, int height) noexcept {
    if (!hostSrc || width <= 0 || height <= 0) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(double);
    const int rc = ensureCapacityBytes(bytes);
    if (rc != 0) return rc;
    const cudaError_t c = cudaMemcpyAsync(dBufA_, hostSrc, bytes, cudaMemcpyHostToDevice,
                                          static_cast<cudaStream_t>(stream_));
    if (c != cudaSuccess) return static_cast<int>(c);
    width_ = width;
    height_ = height;
    isDouble_ = true;
    return 0;
}

int ResidentSession::uploadF32(const float *hostSrc, int width, int height) noexcept {
    if (!hostSrc || width <= 0 || height <= 0) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(float);
    // Reserve double-sized buffers upfront so ensureF64() never reallocates/clobbers dBufA_
    const int rc = ensureCapacityBytes(static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(double));
    if (rc != 0) return rc;
    const cudaError_t c = cudaMemcpyAsync(dBufA_, hostSrc, bytes, cudaMemcpyHostToDevice,
                                          static_cast<cudaStream_t>(stream_));
    if (c != cudaSuccess) return static_cast<int>(c);
    width_ = width;
    height_ = height;
    isDouble_ = false;
    return 0;
}

int ResidentSession::ensureF32() noexcept {
    if (!isDouble_) return 0;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const int rc = ensureBufBCapacityBytes(n * sizeof(float));
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    kF64ToF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        static_cast<const double *>(dBufA_), static_cast<float *>(dBufB_), n);
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    isDouble_ = false;
    return 0;
}

int ResidentSession::ensureF64() noexcept {
    if (isDouble_) return 0;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const int rc = ensureBufBCapacityBytes(n * sizeof(double));
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    kF32ToF64<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        static_cast<const float *>(dBufA_), static_cast<double *>(dBufB_), n);
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    isDouble_ = true;
    return 0;
}

int ResidentSession::downloadF64(double *hostDst) noexcept {
    if (!hostDst || width_ <= 0 || height_ <= 0) return static_cast<int>(cudaErrorInvalidValue);
    int rc = ensureF64();
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    const std::size_t bytes = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * sizeof(double);
    cudaError_t c = cudaMemcpyAsync(hostDst, dBufA_, bytes, cudaMemcpyDeviceToHost, s);
    if (c != cudaSuccess) return static_cast<int>(c);
    return static_cast<int>(cudaStreamSynchronize(s));
}

int ResidentSession::downloadF32(float *hostDst) noexcept {
    if (!hostDst || width_ <= 0 || height_ <= 0) return static_cast<int>(cudaErrorInvalidValue);
    int rc = ensureF32();
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    const std::size_t bytes = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * sizeof(float);
    cudaError_t c = cudaMemcpyAsync(hostDst, dBufA_, bytes, cudaMemcpyDeviceToHost, s);
    if (c != cudaSuccess) return static_cast<int>(c);
    return static_cast<int>(cudaStreamSynchronize(s));
}

int ResidentSession::crop(int x, int y, int w, int h) noexcept {
    if (x < 0 || y < 0 || w <= 0 || h <= 0 || x + w > width_ || y + h > height_) {
        return static_cast<int>(cudaErrorInvalidValue);
    }
    if (x == 0 && y == 0 && w == width_ && h == height_) return 0;
    const std::size_t dstBytes = static_cast<std::size_t>(w) * static_cast<std::size_t>(h) *
                                 (isDouble_ ? sizeof(double) : sizeof(float));
    const int rc = ensureBufBCapacityBytes(dstBytes);
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    const dim3 block(16, 16);
    const dim3 grid((w + 15) / 16, (h + 15) / 16);
    if (isDouble_) {
        kCrop2D<double><<<grid, block, 0, s>>>(
            static_cast<const double *>(dBufA_), width_, static_cast<double *>(dBufB_), x, y, w, h);
    } else {
        kCrop2D<float><<<grid, block, 0, s>>>(
            static_cast<const float *>(dBufA_), width_, static_cast<float *>(dBufB_), x, y, w, h);
    }
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    width_ = w;
    height_ = h;
    return 0;
}

int ResidentSession::computeRange(RangeStats *out) noexcept {
    if (!out || width_ <= 0 || height_ <= 0) return static_cast<int>(cudaErrorInvalidValue);
    int rc = ensureF64();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const unsigned blocks = static_cast<unsigned>(std::min<std::size_t>(256, (n + 255) / 256));
    rc = ensureAuxCapacityBytes(blocks * sizeof(BlockRange));
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    kRangeReduceF64<<<blocks, 256, 0, s>>>(
        static_cast<const double *>(dBufA_), n, static_cast<BlockRange *>(dAux_));
    cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::vector<BlockRange> hostBlocks(blocks);
    c = cudaMemcpyAsync(hostBlocks.data(), dAux_, blocks * sizeof(BlockRange), cudaMemcpyDeviceToHost, s);
    if (c != cudaSuccess) return static_cast<int>(c);
    c = cudaStreamSynchronize(s);
    if (c != cudaSuccess) return static_cast<int>(c);

    RangeStats res;
    bool any = false;
    for (const auto &b : hostBlocks) {
        res.invalidCount += b.invalid;
        if (b.finite == 0) continue;
        if (!any) {
            res.minVal = b.lo;
            res.maxVal = b.hi;
            any = true;
        } else {
            if (b.lo < res.minVal) res.minVal = b.lo;
            if (b.hi > res.maxVal) res.maxVal = b.hi;
        }
        res.finiteCount += b.finite;
    }
    *out = res;
    return 0;
}

int ResidentSession::calibrate(const float *darkHost,
                               const float *gainHost,
                               const std::uint8_t *defectMaskHost,
                               float scatterOffset,
                               bool clampNonNegative) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    if (defectMaskHost) {
        rc = ensureBufBCapacityBytes(n * sizeof(float));
        if (rc != 0) return rc;
    }
    auto s = static_cast<cudaStream_t>(stream_);

    float *dDark = nullptr;
    float *dGain = nullptr;
    unsigned char *dMask = nullptr;
    auto cleanup = [&]() {
        if (dDark) cudaFree(dDark);
        if (dGain) cudaFree(dGain);
        if (dMask) cudaFree(dMask);
    };

    cudaError_t c = cudaSuccess;
    if (darkHost) {
        c = checkedCudaMalloc(reinterpret_cast<void **>(&dDark), n * sizeof(float));
        if (c == cudaSuccess) c = cudaMemcpyAsync(dDark, darkHost, n * sizeof(float), cudaMemcpyHostToDevice, s);
        if (c != cudaSuccess) { cudaStreamSynchronize(s); cleanup(); return static_cast<int>(c); }
    }
    if (gainHost) {
        c = checkedCudaMalloc(reinterpret_cast<void **>(&dGain), n * sizeof(float));
        if (c == cudaSuccess) c = cudaMemcpyAsync(dGain, gainHost, n * sizeof(float), cudaMemcpyHostToDevice, s);
        if (c != cudaSuccess) { cudaStreamSynchronize(s); cleanup(); return static_cast<int>(c); }
    }
    if (darkHost || gainHost || scatterOffset != 0.0f) {
        kCalibrateLinear<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
            static_cast<float *>(dBufA_), dDark, dGain, scatterOffset, clampNonNegative ? 1 : 0, n);
        c = cudaGetLastError();
        if (c != cudaSuccess) { cudaStreamSynchronize(s); cleanup(); return static_cast<int>(c); }
    }
    if (defectMaskHost) {
        c = checkedCudaMalloc(reinterpret_cast<void **>(&dMask), n);
        if (c == cudaSuccess) c = cudaMemcpyAsync(dMask, defectMaskHost, n, cudaMemcpyHostToDevice, s);
        if (c != cudaSuccess) { cudaStreamSynchronize(s); cleanup(); return static_cast<int>(c); }
        const dim3 block(16, 16);
        const dim3 grid((width_ + 15) / 16, (height_ + 15) / 16);
        kDefectRepair<<<grid, block, 0, s>>>(
            static_cast<const float *>(dBufA_), static_cast<float *>(dBufB_), dMask, width_, height_);
        c = cudaGetLastError();
        if (c == cudaSuccess) {
            std::swap(dBufA_, dBufB_);
            std::swap(capA_, capB_);
        }
    }
    const cudaError_t syncRc = cudaStreamSynchronize(s);
    if (c == cudaSuccess) c = syncRc;
    cleanup();
    return static_cast<int>(c);
}

int ResidentSession::boxFilter(int radius) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const int r = std::max(1, radius);
    const std::vector<float> kernel(static_cast<std::size_t>(2 * r + 1),
                                    1.0f / static_cast<float>(2 * r + 1));
    const std::size_t bytes = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = runSeparable1D(static_cast<cudaStream_t>(stream_),
                        static_cast<const float *>(dBufA_),
                        static_cast<float *>(dAux_),
                        static_cast<float *>(dBufB_),
                        width_, height_, kernel);
    if (rc != 0) return rc;
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    return 0;
}

int ResidentSession::gaussianFilter(int radius, float sigma) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const int r = std::max(1, radius);
    const auto kernel = makeGaussianKernel1D(r, sigma > 0.0f ? sigma : static_cast<float>(r) * 0.5f);
    const std::size_t bytes = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = runSeparable1D(static_cast<cudaStream_t>(stream_),
                        static_cast<const float *>(dBufA_),
                        static_cast<float *>(dAux_),
                        static_cast<float *>(dBufB_),
                        width_, height_, kernel);
    if (rc != 0) return rc;
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    return 0;
}

int ResidentSession::bilateralFilter(int radius, float sigmaColor, float sigmaSpace) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t bytes = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    const int r = std::clamp(radius, 1, 15);
    const double sSpace = std::max(0.1, static_cast<double>(sigmaSpace));
    const double sColor = std::max(1e-6, static_cast<double>(sigmaColor));
    auto s = static_cast<cudaStream_t>(stream_);
    const dim3 block(16, 16);
    const dim3 grid((width_ + 15) / 16, (height_ + 15) / 16);
    kBilateralF32<<<grid, block, 0, s>>>(
        static_cast<const float *>(dBufA_), static_cast<float *>(dBufB_),
        width_, height_, r, 1.0 / (2.0 * sSpace * sSpace), 1.0 / (2.0 * sColor * sColor));
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    return 0;
}

int ResidentSession::morphology(const MorphParams &p) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const int r = std::clamp(p.radius, 1, 30);
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const std::size_t bytes = n * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    auto s = static_cast<cudaStream_t>(stream_);
    const dim3 block(16, 16);
    const dim3 grid((width_ + 15) / 16, (height_ + 15) / 16);

    auto step = [&](const float *src, float *dst, int isDilate) -> int {
        kMorphStepF32<<<grid, block, 0, s>>>(src, dst, width_, height_, r, p.shape, isDilate);
        return static_cast<int>(cudaGetLastError());
    };

    if (p.op == 0 || p.op == 1) { // erode / dilate
        rc = step(static_cast<const float *>(dBufA_), static_cast<float *>(dBufB_), p.op == 1 ? 1 : 0);
        if (rc != 0) return rc;
        std::swap(dBufA_, dBufB_);
        std::swap(capA_, capB_);
        return 0;
    }
    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) return rc;
    if (p.op == 2 || p.op == 3) { // open / close
        const int first = (p.op == 2) ? 0 : 1;
        rc = step(static_cast<const float *>(dBufA_), static_cast<float *>(dAux_), first);
        if (rc == 0) rc = step(static_cast<const float *>(dAux_), static_cast<float *>(dBufB_), 1 - first);
        if (rc != 0) return rc;
        std::swap(dBufA_, dBufB_);
        std::swap(capA_, capB_);
        return 0;
    }
    if (p.op == 4) { // gradient = dilate - erode
        rc = step(static_cast<const float *>(dBufA_), static_cast<float *>(dAux_), 1);
        if (rc == 0) rc = step(static_cast<const float *>(dBufA_), static_cast<float *>(dBufB_), 0);
        if (rc != 0) return rc;
        kSubF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
            static_cast<const float *>(dAux_), static_cast<const float *>(dBufB_), static_cast<float *>(dBufA_), n);
        return static_cast<int>(cudaGetLastError());
    }
    if (p.op == 5 || p.op == 6) { // tophat = src - open, blackhat = close - src
        const int first = (p.op == 5) ? 0 : 1;
        rc = step(static_cast<const float *>(dBufA_), static_cast<float *>(dAux_), first);
        if (rc == 0) rc = step(static_cast<const float *>(dAux_), static_cast<float *>(dBufB_), 1 - first);
        if (rc != 0) return rc;
        if (p.op == 5) {
            kSubF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
                static_cast<const float *>(dBufA_), static_cast<const float *>(dBufB_), static_cast<float *>(dAux_), n);
        } else {
            kSubF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
                static_cast<const float *>(dBufB_), static_cast<const float *>(dBufA_), static_cast<float *>(dAux_), n);
        }
        const cudaError_t c = cudaGetLastError();
        if (c != cudaSuccess) return static_cast<int>(c);
        std::swap(dBufA_, dAux_);
        std::swap(capA_, capAux_);
        return 0;
    }
    return static_cast<int>(cudaErrorInvalidValue);
}

int ResidentSession::invert(float maxVal) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    auto s = static_cast<cudaStream_t>(stream_);
    kInvertF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(static_cast<float *>(dBufA_), maxVal, n);
    return static_cast<int>(cudaGetLastError());
}

int ResidentSession::usmSharpen(int radius, float sigma, float amount, float threshold) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const std::size_t bytes = n * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) return rc;
    const auto kernel = makeGaussianKernel1D(std::max(1, radius), sigma > 0.0f ? sigma : 1.5f);
    auto s = static_cast<cudaStream_t>(stream_);
    rc = runSeparable1D(s, static_cast<const float *>(dBufA_), static_cast<float *>(dAux_),
                        static_cast<float *>(dBufB_), width_, height_, kernel);
    if (rc != 0) return rc;
    kUsmCombineF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        static_cast<const float *>(dBufA_), static_cast<const float *>(dBufB_),
        static_cast<float *>(dAux_), amount, threshold, n);
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dAux_);
    std::swap(capA_, capAux_);
    return 0;
}

int ResidentSession::backgroundSubtract(int radius, float sigma, float strength) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const std::size_t bytes = n * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) return rc;
    const auto kernel = makeGaussianKernel1D(std::max(1, radius), sigma > 0.0f ? sigma : 15.0f);
    auto s = static_cast<cudaStream_t>(stream_);
    rc = runSeparable1D(s, static_cast<const float *>(dBufA_), static_cast<float *>(dAux_),
                        static_cast<float *>(dBufB_), width_, height_, kernel);
    if (rc != 0) return rc;
    kBgSubCombineF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        static_cast<const float *>(dBufA_), static_cast<const float *>(dBufB_),
        static_cast<float *>(dAux_), strength, n);
    const cudaError_t c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    std::swap(dBufA_, dAux_);
    std::swap(capA_, capAux_);
    return 0;
}

int ResidentSession::multiscaleEnhance(float sigmaFine, float sigmaCoarse, float fineGain, float coarseGain) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const std::size_t bytes = n * sizeof(float);
    rc = ensureBufBCapacityBytes(bytes);
    if (rc != 0) return rc;
    float *dFine = nullptr;
    cudaError_t c = checkedCudaMalloc(reinterpret_cast<void **>(&dFine), bytes);
    if (c != cudaSuccess) return static_cast<int>(c);

    rc = ensureAuxCapacityBytes(bytes);
    if (rc != 0) { cudaFree(dFine); return rc; }
    auto s = static_cast<cudaStream_t>(stream_);
    const int rFine = std::max(1, static_cast<int>(std::ceil(sigmaFine * 3.0f)));
    const int rCoarse = std::max(rFine + 1, static_cast<int>(std::ceil(sigmaCoarse * 3.0f)));
    rc = runSeparable1D(s, static_cast<const float *>(dBufA_), static_cast<float *>(dAux_),
                        dFine, width_, height_, makeGaussianKernel1D(rFine, sigmaFine));
    if (rc == 0) {
        rc = runSeparable1D(s, static_cast<const float *>(dBufA_), static_cast<float *>(dAux_),
                            static_cast<float *>(dBufB_), width_, height_, makeGaussianKernel1D(rCoarse, sigmaCoarse));
    }
    if (rc == 0) {
        kMultiscaleCombineF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
            static_cast<const float *>(dBufA_), dFine, static_cast<const float *>(dBufB_),
            static_cast<float *>(dAux_), fineGain, coarseGain, n);
        c = cudaGetLastError();
        rc = static_cast<int>(c);
    }
    const cudaError_t syncRc = cudaStreamSynchronize(s);
    if (rc == 0 && syncRc != cudaSuccess) rc = static_cast<int>(syncRc);
    cudaFree(dFine);
    if (rc == 0) {
        std::swap(dBufA_, dAux_);
        std::swap(capA_, capAux_);
    }
    return rc;
}

int ResidentSession::fftFilter(const FftFilterParams &params) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    rc = ensureBufBCapacityBytes(n * sizeof(float));
    if (rc != 0) return rc;
    const int specW = width_ / 2 + 1;
    const std::size_t specBytes = static_cast<std::size_t>(height_) * static_cast<std::size_t>(specW) * sizeof(cufftComplex);
    cufftComplex *dSpec = nullptr;
    if (checkedCudaMalloc(reinterpret_cast<void **>(&dSpec), specBytes) != cudaSuccess)
        return static_cast<int>(cudaErrorMemoryAllocation);

    auto s = static_cast<cudaStream_t>(stream_);
    cufftHandle fwd = 0, inv = 0;
    bool hasFwd = false, hasInv = false;
    cufftResult fr = cufftPlan2d(&fwd, height_, width_, CUFFT_R2C);
    if (fr == CUFFT_SUCCESS) {
        hasFwd = true;
        fr = cufftPlan2d(&inv, height_, width_, CUFFT_C2R);
        if (fr == CUFFT_SUCCESS) hasInv = true;
    }
    if (fr == CUFFT_SUCCESS) fr = cufftSetStream(fwd, s);
    if (fr == CUFFT_SUCCESS) fr = cufftSetStream(inv, s);
    if (fr == CUFFT_SUCCESS) {
        fr = cufftExecR2C(fwd, static_cast<cufftReal *>(dBufA_), dSpec);
    }
    if (fr == CUFFT_SUCCESS) {
        const dim3 block(16, 16);
        const dim3 grid((specW + 15) / 16, (height_ + 15) / 16);
        kApplyFreqMaskR2C<<<grid, block, 0, s>>>(dSpec, width_, height_, specW, params);
        if (cudaGetLastError() != cudaSuccess) fr = CUFFT_EXEC_FAILED;
    }
    if (fr == CUFFT_SUCCESS) {
        fr = cufftExecC2R(inv, dSpec, static_cast<cufftReal *>(dBufB_));
    }
    if (fr == CUFFT_SUCCESS) {
        kScaleF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
            static_cast<float *>(dBufB_), 1.0f / static_cast<float>(n), n);
        if (cudaGetLastError() != cudaSuccess) fr = CUFFT_EXEC_FAILED;
    }
    const cudaError_t syncRc = cudaStreamSynchronize(s);
    if (syncRc != cudaSuccess && fr == CUFFT_SUCCESS) fr = CUFFT_EXEC_FAILED;
    if (hasFwd) cufftDestroy(fwd);
    if (hasInv) cufftDestroy(inv);
    cudaFree(dSpec);
    if (fr != CUFFT_SUCCESS) return static_cast<int>(cudaErrorUnknown);
    std::swap(dBufA_, dBufB_);
    std::swap(capA_, capB_);
    return 0;
}

int ResidentSession::deconvolve(const DeconvParams &params) noexcept {
    int rc = ensureF32();
    if (rc != 0) return rc;
    const int specW = width_ / 2 + 1;
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    rc = ensureBufBCapacityBytes(n * sizeof(float));
    if (rc != 0) return rc;
    const std::size_t specBytes = static_cast<std::size_t>(height_) * static_cast<std::size_t>(specW) * sizeof(cufftComplex);

    cufftComplex *dSpec = nullptr;
    if (checkedCudaMalloc(reinterpret_cast<void **>(&dSpec), specBytes) != cudaSuccess)
        return static_cast<int>(cudaErrorMemoryAllocation);
    auto s = static_cast<cudaStream_t>(stream_);
    cufftHandle fwd = 0, inv = 0;
    bool hasFwd = false, hasInv = false;
    cufftResult fr = cufftPlan2d(&fwd, height_, width_, CUFFT_R2C);
    if (fr == CUFFT_SUCCESS) {
        hasFwd = true;
        fr = cufftPlan2d(&inv, height_, width_, CUFFT_C2R);
        if (fr == CUFFT_SUCCESS) hasInv = true;
    }
    if (fr == CUFFT_SUCCESS) fr = cufftSetStream(fwd, s);
    if (fr == CUFFT_SUCCESS) fr = cufftSetStream(inv, s);

    const dim3 block(16, 16);
    const dim3 grid((specW + 15) / 16, (height_ + 15) / 16);
    const double sigma = std::max(0.2, params.psfSigma);

    if (fr == CUFFT_SUCCESS && params.method == 0) {
        // Wiener Deconvolution via cuFFT
        fr = cufftExecR2C(fwd, static_cast<cufftReal *>(dBufA_), dSpec);
        if (fr == CUFFT_SUCCESS) {
            kApplyWienerGaussianR2C<<<grid, block, 0, s>>>(dSpec, width_, height_, specW, sigma, params.noiseToSignal);
            if (cudaGetLastError() != cudaSuccess) fr = CUFFT_EXEC_FAILED;
        }
        if (fr == CUFFT_SUCCESS) {
            fr = cufftExecC2R(inv, dSpec, static_cast<cufftReal *>(dBufB_));
        }
        const cudaError_t syncRc = cudaStreamSynchronize(s);
        if (syncRc != cudaSuccess && fr == CUFFT_SUCCESS) fr = CUFFT_EXEC_FAILED;
        if (fr == CUFFT_SUCCESS) {
            std::swap(dBufA_, dBufB_);
            std::swap(capA_, capB_);
        }
    } else if (fr == CUFFT_SUCCESS) {
        // Richardson-Lucy Deconvolution via cuFFT (symmetric Gaussian PSF)
        float *dEst = nullptr;
        float *dRatio = nullptr;
        if (checkedCudaMalloc(reinterpret_cast<void **>(&dEst), n * sizeof(float)) != cudaSuccess ||
            checkedCudaMalloc(reinterpret_cast<void **>(&dRatio), n * sizeof(float)) != cudaSuccess) {
            if (dEst) cudaFree(dEst);
            if (dRatio) cudaFree(dRatio);
            if (hasFwd) cufftDestroy(fwd);
            if (hasInv) cufftDestroy(inv);
            cudaFree(dSpec);
            return static_cast<int>(cudaErrorMemoryAllocation);
        }
        if (cudaMemcpyAsync(dEst, dBufA_, n * sizeof(float), cudaMemcpyDeviceToDevice, s) != cudaSuccess)
            fr = CUFFT_EXEC_FAILED;
        const int iters = std::clamp(params.iterations, 1, 100);
        for (int it = 0; it < iters && fr == CUFFT_SUCCESS; ++it) {
            fr = cufftExecR2C(fwd, dEst, dSpec);
            if (fr != CUFFT_SUCCESS) break;
            kApplyGaussianPsfR2C<<<grid, block, 0, s>>>(dSpec, width_, height_, specW, sigma);
            if (cudaGetLastError() != cudaSuccess) { fr = CUFFT_EXEC_FAILED; break; }
            fr = cufftExecC2R(inv, dSpec, static_cast<cufftReal *>(dBufB_));
            if (fr != CUFFT_SUCCESS) break;
            kRlRatioF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
                static_cast<const float *>(dBufA_), static_cast<const float *>(dBufB_), dRatio, n);
            if (cudaGetLastError() != cudaSuccess) { fr = CUFFT_EXEC_FAILED; break; }
            fr = cufftExecR2C(fwd, dRatio, dSpec);
            if (fr != CUFFT_SUCCESS) break;
            kApplyGaussianPsfR2C<<<grid, block, 0, s>>>(dSpec, width_, height_, specW, sigma);
            if (cudaGetLastError() != cudaSuccess) { fr = CUFFT_EXEC_FAILED; break; }
            fr = cufftExecC2R(inv, dSpec, static_cast<cufftReal *>(dBufB_));
            if (fr != CUFFT_SUCCESS) break;
            kRlUpdateF32<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
                dEst, static_cast<const float *>(dBufB_), n);
            if (cudaGetLastError() != cudaSuccess) { fr = CUFFT_EXEC_FAILED; break; }
        }
        if (fr == CUFFT_SUCCESS) {
            if (cudaMemcpyAsync(dBufA_, dEst, n * sizeof(float), cudaMemcpyDeviceToDevice, s) != cudaSuccess)
                fr = CUFFT_EXEC_FAILED;
        }
        const cudaError_t syncRc = cudaStreamSynchronize(s);
        if (syncRc != cudaSuccess && fr == CUFFT_SUCCESS) fr = CUFFT_EXEC_FAILED;
        cudaFree(dEst);
        cudaFree(dRatio);
    }

    if (hasFwd) cufftDestroy(fwd);
    if (hasInv) cufftDestroy(inv);
    cudaFree(dSpec);
    return (fr == CUFFT_SUCCESS) ? 0 : static_cast<int>(cudaErrorUnknown);
}

int ResidentSession::mapAndDownload(int targetType,
                                    int validBits,
                                    bool mapped,
                                    double low,
                                    double high,
                                    void *hostOutBytes,
                                    std::uint64_t *clippedOut) noexcept {
    if (!hostOutBytes || width_ <= 0 || height_ <= 0 || targetType < 0 || targetType > 8) {
        return static_cast<int>(cudaErrorInvalidValue);
    }
    int rc = ensureF64();
    if (rc != 0) return rc;

    constexpr int kBytes[9] = {1, 2, 2, 4, 1, 3, 3, 4, 4};
    constexpr bool kNeg[9] = {false, false, true, true, true, false, true, false, true};
    const int bpp = kBytes[targetType];
    const int bits = (validBits > 0 && validBits <= bpp * 8) ? validBits : (bpp * 8);
    const double typeMin = (targetType == 3) ? -static_cast<double>(std::numeric_limits<float>::max())
                           : kNeg[targetType] ? -std::ldexp(1.0, bits - 1)
                                              : 0.0;
    const double typeMax = (targetType == 3) ? static_cast<double>(std::numeric_limits<float>::max())
                                             : (std::ldexp(1.0, bits - int(kNeg[targetType])) - 1.0);

    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    const std::size_t outBytes = n * static_cast<std::size_t>(bpp);
    rc = ensureAuxCapacityBytes(outBytes + sizeof(unsigned long long));
    if (rc != 0) return rc;

    auto s = static_cast<cudaStream_t>(stream_);
    auto *dOut = static_cast<unsigned char *>(dAux_);
    auto *dClip = reinterpret_cast<unsigned long long *>(dOut + ((outBytes + 7) & ~std::size_t(7)));
    if (capAux_ < ((outBytes + 7) & ~std::size_t(7)) + sizeof(unsigned long long)) {
        rc = ensureAuxCapacityBytes(((outBytes + 7) & ~std::size_t(7)) + sizeof(unsigned long long));
        if (rc != 0) return rc;
        dOut = static_cast<unsigned char *>(dAux_);
        dClip = reinterpret_cast<unsigned long long *>(dOut + ((outBytes + 7) & ~std::size_t(7)));
    }
    cudaError_t c = cudaMemsetAsync(dClip, 0, sizeof(unsigned long long), s);
    if (c != cudaSuccess) return static_cast<int>(c);
    kMapOutputF64<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        static_cast<const double *>(dBufA_), n, targetType, bpp, typeMin, typeMax,
        mapped ? 1 : 0, low, high, dOut, dClip);
    c = cudaGetLastError();
    if (c != cudaSuccess) return static_cast<int>(c);
    c = cudaMemcpyAsync(hostOutBytes, dOut, outBytes, cudaMemcpyDeviceToHost, s);
    unsigned long long clippedHost = 0;
    if (c == cudaSuccess) {
        c = cudaMemcpyAsync(&clippedHost, dClip, sizeof(unsigned long long), cudaMemcpyDeviceToHost, s);
        const cudaError_t syncRc = cudaStreamSynchronize(s);
        if (c == cudaSuccess) c = syncRc;
    }
    if (c == cudaSuccess && clippedOut) *clippedOut = static_cast<std::uint64_t>(clippedHost);
    return static_cast<int>(c);
}

// ============================================================================
// FrameAccumulator
// ============================================================================

FrameAccumulator::FrameAccumulator() noexcept = default;
FrameAccumulator::~FrameAccumulator() noexcept { release(); }

void FrameAccumulator::release() noexcept {
    if (stream_) {
        auto s = static_cast<cudaStream_t>(stream_);
        cudaStreamSynchronize(s);
        cudaStreamDestroy(s);
        stream_ = nullptr;
    }
    if (dAccum_) { cudaFree(dAccum_); dAccum_ = nullptr; }
    if (dTemp_)  { cudaFree(dTemp_);  dTemp_  = nullptr; }
    width_ = height_ = frameCount_ = 0;
}

int FrameAccumulator::reset(int width, int height) noexcept {
    if (width <= 0 || height <= 0) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t bytes = static_cast<std::size_t>(width) * static_cast<std::size_t>(height) * sizeof(double);
    if (width != width_ || height != height_ || !dAccum_ || !dTemp_) {
        release();
        cudaStream_t s = nullptr;
        if (cudaStreamCreateWithFlags(&s, cudaStreamNonBlocking) != cudaSuccess)
            return static_cast<int>(cudaErrorUnknown);
        stream_ = s;
        if (checkedCudaMalloc(reinterpret_cast<void **>(&dAccum_), bytes) != cudaSuccess ||
            checkedCudaMalloc(reinterpret_cast<void **>(&dTemp_), bytes) != cudaSuccess) {
            release();
            return static_cast<int>(cudaErrorMemoryAllocation);
        }
        width_ = width;
        height_ = height;
    }
    const cudaError_t mc = cudaMemsetAsync(dAccum_, 0, bytes, static_cast<cudaStream_t>(stream_));
    if (mc != cudaSuccess) return static_cast<int>(mc);
    frameCount_ = 0;
    return 0;
}

int FrameAccumulator::addFrameF64(const double *hostFrame) noexcept {
    if (!hostFrame || !dAccum_ || !dTemp_) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    auto s = static_cast<cudaStream_t>(stream_);
    cudaError_t c = cudaMemcpyAsync(dTemp_, hostFrame, n * sizeof(double), cudaMemcpyHostToDevice, s);
    if (c != cudaSuccess) return static_cast<int>(c);
    kAccumAddF64<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(dAccum_, dTemp_, n);
    c = cudaGetLastError();
    if (c == cudaSuccess) ++frameCount_;
    return static_cast<int>(c);
}

int FrameAccumulator::finalizeAverageF64(double *hostOut) noexcept {
    if (!hostOut || !dAccum_ || frameCount_ <= 0) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    auto s = static_cast<cudaStream_t>(stream_);
    kAccumScaleF64<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
        dAccum_, 1.0 / static_cast<double>(frameCount_), n);
    cudaError_t c = cudaGetLastError();
    if (c == cudaSuccess) c = cudaMemcpyAsync(hostOut, dAccum_, n * sizeof(double), cudaMemcpyDeviceToHost, s);
    if (c == cudaSuccess) c = cudaStreamSynchronize(s);
    return static_cast<int>(c);
}

int FrameAccumulator::pushRecursiveF64(const double *hostFrame,
                                       double alpha,
                                       bool adaptiveMotion,
                                       double motionThreshold,
                                       double motionBoost,
                                       double *hostOut) noexcept {
    if (!hostFrame || !hostOut || !dAccum_ || !dTemp_) return static_cast<int>(cudaErrorInvalidValue);
    const std::size_t n = static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_);
    auto s = static_cast<cudaStream_t>(stream_);
    cudaError_t c = cudaMemcpyAsync(dTemp_, hostFrame, n * sizeof(double), cudaMemcpyHostToDevice, s);
    if (c != cudaSuccess) return static_cast<int>(c);
    if (frameCount_ == 0) {
        c = cudaMemcpyAsync(dAccum_, dTemp_, n * sizeof(double), cudaMemcpyDeviceToDevice, s);
    } else {
        kRecursiveUpdateF64<<<static_cast<unsigned>((n + 255) / 256), 256, 0, s>>>(
            dAccum_, dTemp_, alpha, adaptiveMotion ? 1 : 0, motionThreshold, motionBoost, n);
        c = cudaGetLastError();
    }
    if (c == cudaSuccess) {
        ++frameCount_;
        c = cudaMemcpyAsync(hostOut, dAccum_, n * sizeof(double), cudaMemcpyDeviceToHost, s);
    }
    if (c == cudaSuccess) c = cudaStreamSynchronize(s);
    return static_cast<int>(c);
}

} // namespace ct::proc::cuda

// Legacy C entry point preserved for backward compatibility (stack-local session avoids exit-time teardown hazards)
extern "C" int ctCudaMap(const double *input, unsigned short *output, size_t n, double low, double high) {
    if (!input || !output || n == 0) return static_cast<int>(cudaErrorInvalidValue);
    ct::proc::cuda::ResidentSession session;
    // Upload as 1D strip (n x 1) when called directly via legacy API
    const int w = static_cast<int>(std::min<std::size_t>(n, 65536));
    const int h = static_cast<int>((n + static_cast<std::size_t>(w) - 1) / static_cast<std::size_t>(w));
    if (static_cast<std::size_t>(w) * static_cast<std::size_t>(h) == n) {
        int rc = session.uploadF64(input, w, h);
        if (rc != 0) return rc;
        return session.mapAndDownload(1 /*UInt16*/, 16, true, low, high, output, nullptr);
    }
    // Non-rectangular fallback (serialized against process-wide VRAM budget)
    cudaError_t rc = cudaSuccess;
    cudaStream_t stream = nullptr;
    double *dSrc = nullptr;
    unsigned short *dDst = nullptr;
    auto cleanup = [&]() {
        if (stream) { cudaStreamSynchronize(stream); cudaStreamDestroy(stream); }
        if (dSrc) cudaFree(dSrc);
        if (dDst) cudaFree(dDst);
    };
    if ((rc = cudaStreamCreateWithFlags(&stream, cudaStreamNonBlocking)) != cudaSuccess ||
        (rc = ct::proc::cuda::checkedCudaMalloc(reinterpret_cast<void **>(&dSrc), n * sizeof(double))) != cudaSuccess ||
        (rc = ct::proc::cuda::checkedCudaMalloc(reinterpret_cast<void **>(&dDst), n * sizeof(unsigned short))) != cudaSuccess ||
        (rc = cudaMemcpyAsync(dSrc, input, n * sizeof(double), cudaMemcpyHostToDevice, stream)) != cudaSuccess) {
        cleanup();
        return static_cast<int>(rc);
    }
    ct::proc::cuda::kMapU16Legacy<<<static_cast<unsigned>((n + 255) / 256), 256, 0, stream>>>(
        dSrc, dDst, n, low, high);
    if ((rc = cudaGetLastError()) == cudaSuccess) {
        rc = cudaMemcpyAsync(output, dDst, n * sizeof(unsigned short), cudaMemcpyDeviceToHost, stream);
    }
    if (rc == cudaSuccess) rc = cudaStreamSynchronize(stream);
    cleanup();
    return static_cast<int>(rc);
}
