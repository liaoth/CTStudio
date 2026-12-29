#include "processing/helical/HelicalCuda.h"

#include <cuda_runtime.h>
#include <cufft.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::helical::cuda {
namespace {

std::string cudaErrStr(cudaError_t e, const char *ctx) {
    return std::string("CUDA error in ") + ctx + ": " + cudaGetErrorString(e);
}

std::string cufftErrStr(cufftResult r, const char *ctx) {
    return std::string("cuFFT error in ") + ctx + ": code " + std::to_string(static_cast<int>(r));
}

// ============================================================================
// Kernels
// ============================================================================

__global__ void kAirDriftSum(const float *raw,
                             const float *air,
                             int rows,
                             int cols,
                             int borderW,
                             double *outSum) {
    __shared__ double sdata[256];
    const int tid = threadIdx.x;
    const int idx = blockIdx.x * blockDim.x + tid;
    const int total = rows * borderW * 2;
    double acc = 0.0;
    for (int i = idx; i < total; i += gridDim.x * blockDim.x) {
        const int r = i / (borderW * 2);
        const int rem = i - r * (borderW * 2);
        const int c = (rem < borderW) ? rem : (cols - 1 - (rem - borderW));
        const std::size_t off = static_cast<std::size_t>(r) * cols + c;
        const float a = fmaxf(1.0f, air[off]);
        acc += static_cast<double>(raw[off] / a);
    }
    sdata[tid] = acc;
    __syncthreads();
    for (int s = 128; s > 0; s >>= 1) {
        if (tid < s) sdata[tid] += sdata[tid + s];
        __syncthreads();
    }
    if (tid == 0) atomicAdd(outSum, sdata[0]);
}

__global__ void kPreprocessProjection(const float *raw,
                                      const float *air,
                                      const double *driftSumPtr,
                                      int driftCount,
                                      int rows,
                                      int cols,
                                      int vertFlip,
                                      int horizFlip,
                                      int bhcEnabled,
                                      float bhcC0,
                                      float bhcC1,
                                      float bhcC2,
                                      float *outAtt) {
    const int c = blockIdx.x * blockDim.x + threadIdx.x;
    const int r = blockIdx.y * blockDim.y + threadIdx.y;
    if (c >= cols || r >= rows) return;

    float drift = 1.0f;
    if (driftSumPtr && driftCount > 0) {
        const double d = (*driftSumPtr) / static_cast<double>(driftCount);
        if (d > 1e-4 && d < 1e4) drift = static_cast<float>(d);
    }

    const int srcR = vertFlip ? (rows - 1 - r) : r;
    const int srcC = horizFlip ? (cols - 1 - c) : c;
    const std::size_t srcOff = static_cast<std::size_t>(srcR) * cols + srcC;
    const float denom = fmaxf(1.0f, air[srcOff]) * drift;
    const float ratio = fminf(2.0f, fmaxf(1e-4f, raw[srcOff] / denom));
    float att = -logf(ratio);
    if (bhcEnabled && att > 0.0f) {
        att = fmaxf(0.0f, bhcC0 * att + bhcC1 * att * att + bhcC2 * att * att * att);
    }
    outAtt[static_cast<std::size_t>(r) * cols + c] = att;
}

__global__ void kConstantDirDiff(const float *p0,
                                 const float *p1,
                                 const float *coeffCol,
                                 const float *coeffRow,
                                 const float *lenCorr,
                                 int rows,
                                 int cols,
                                 float inv4ds,
                                 float inv4ps,
                                 float *outDiff) {
    const int c = blockIdx.x * blockDim.x + threadIdx.x;
    const int r = blockIdx.y * blockDim.y + threadIdx.y;
    if (c >= cols || r >= rows) return;
    if (r >= rows - 1 || c >= cols - 1) {
        outDiff[static_cast<std::size_t>(r) * cols + c] = 0.0f;
        return;
    }

    const std::size_t o00 = static_cast<std::size_t>(r) * cols + c;
    const std::size_t o10 = o00 + cols;
    const float a00 = p0[o00], a01 = p0[o00 + 1], a10 = p0[o10], a11 = p0[o10 + 1];
    const float b00 = p1[o00], b01 = p1[o00 + 1], b10 = p1[o10], b11 = p1[o10 + 1];

    const float dProj = ((b00 - a00) + (b10 - a10) + (b01 - a01) + (b11 - a11)) * inv4ds;
    const float dRow = ((a10 - a00) + (a11 - a01) + (b10 - b00) + (b11 - b01)) * inv4ps;
    const float dCol = ((a01 - a00) + (a11 - a10) + (b01 - b00) + (b11 - b10)) * inv4ps;

    const std::size_t dOff = static_cast<std::size_t>(r) * (cols - 1) + c;
    outDiff[o00] = (dProj + dCol * coeffCol[dOff] + dRow * coeffRow[dOff]) * lenCorr[dOff];
}

__global__ void kForwardRebinPad(const float *diff,
                                 const std::int32_t *fwdIdx,
                                 const float *fwdFrac,
                                 int detCols,
                                 int rebinRows,
                                 int nFft,
                                 float *fftRealBuf) {
    const int c = blockIdx.x * blockDim.x + threadIdx.x;
    const int ir = blockIdx.y * blockDim.y + threadIdx.y;
    if (c >= nFft || ir >= rebinRows) return;

    const std::size_t dstOff = static_cast<std::size_t>(ir) * nFft + c;
    if (c >= detCols) {
        fftRealBuf[dstOff] = 0.0f;
        return;
    }
    const std::size_t tabOff = static_cast<std::size_t>(ir) * detCols + c;
    const int idx = fwdIdx[tabOff];
    const float f = fwdFrac[tabOff];
    const float v0 = diff[static_cast<std::size_t>(idx) * detCols + c];
    const float v1 = diff[static_cast<std::size_t>(idx + 1) * detCols + c];
    fftRealBuf[dstOff] = v0 * (1.0f - f) + v1 * f;
}

__global__ void kComplexMulBroadcast(cufftComplex *dataSpec,
                                     const cufftComplex *kernSpec,
                                     int nComplex,
                                     int rebinRows,
                                     float invNFft) {
    const int c = blockIdx.x * blockDim.x + threadIdx.x;
    const int ir = blockIdx.y * blockDim.y + threadIdx.y;
    if (c >= nComplex || ir >= rebinRows) return;

    const std::size_t off = static_cast<std::size_t>(ir) * nComplex + c;
    const cufftComplex a = dataSpec[off];
    const cufftComplex b = kernSpec[c];
    cufftComplex res;
    res.x = (a.x * b.x - a.y * b.y) * invNFft;
    res.y = (a.x * b.y + a.y * b.x) * invNFft;
    dataSpec[off] = res;
}

__global__ void kReverseRebinTd(const float *convReal,
                                const std::int32_t *revIdx0,
                                const float *revFrac0,
                                const float *tdMask,
                                int detRows,
                                int detCols,
                                int nFft,
                                float *outFilt) {
    const int c = blockIdx.x * blockDim.x + threadIdx.x;
    const int r = blockIdx.y * blockDim.y + threadIdx.y;
    if (c >= detCols || r >= detRows) return;

    const std::size_t off = static_cast<std::size_t>(r) * detCols + c;
    const float td = tdMask[off];
    if (td == 0.0f) {
        outFilt[off] = 0.0f;
        return;
    }
    const int idx = revIdx0[off];
    const float f = revFrac0[off];
    const int hCol = (detCols - 1) + c;
    const float v0 = convReal[static_cast<std::size_t>(idx) * nFft + hCol];
    const float v1 = convReal[static_cast<std::size_t>(idx + 1) * nFft + hCol];
    outFilt[off] = (v0 * (1.0f - f) + v1 * f) * td;
}

// Fused exact Noo et al. Eq. (74) helical cone-beam backprojection + 1/(SOD - X cos - Y sin)
// weight in a single pass with zero separate bp_volume buffer!
// Each (ix, iy) thread computes horizontal ray geometry once and marches a z-tile for high L2 reuse.
__global__ void kFusedBackprojectSlab(const float * __restrict__ filtProj,
                                      float * __restrict__ recVol,
                                      int detRows,
                                      int detCols,
                                      int nx,
                                      int ny,
                                      int nz,
                                      float xMin,
                                      float yMin,
                                      float zMin,
                                      float voxMm,
                                      float sod,
                                      float sdd,
                                      float invPsize,
                                      float invProjs,
                                      float uCor, float vCenterPx,
                                      float cosT,
                                      float sinT,
                                      float sourceZ) {
    const int ix = blockIdx.x * blockDim.x + threadIdx.x;
    const int iy = blockIdx.y * blockDim.y + threadIdx.y;
    if (ix >= nx || iy >= ny) return;

    const float X = xMin + (static_cast<float>(ix) + 0.5f) * voxMm;
    const float Y = yMin + (static_cast<float>(iy) + 0.5f) * voxMm;
    const float denom = sod - X * cosT - Y * sinT;
    if (denom <= 1e-3f) return;

    const float invDenom = 1.0f / denom;
    const float uMm = sdd * (-X * sinT + Y * cosT) * invDenom;
    const float colF = uMm * invPsize + uCor;
    const float maxCol = static_cast<float>(detCols - 1) - 1e-4f;
    if (colF < 0.0f || colF >= maxCol) return;

    const int c0 = static_cast<int>(colF);
    const float cf = colF - static_cast<float>(c0);
    const float omCf = 1.0f - cf;
    const float scale = invDenom * invProjs;
    const float sddInvDenomInvPs = sdd * invDenom * invPsize;
    const float maxRow = static_cast<float>(detRows - 1) - 1e-4f;

    const int zTile = 16;
    const int z0 = blockIdx.z * zTile;
    const int z1 = min(nz, z0 + zTile);
    const std::size_t sliceStride = static_cast<std::size_t>(ny) * nx;
    const std::size_t xyOff = static_cast<std::size_t>(iy) * nx + ix;

    for (int iz = z0; iz < z1; ++iz) {
        const float Z = zMin + (static_cast<float>(iz) + 0.5f) * voxMm;
        const float rowF = (Z - sourceZ) * sddInvDenomInvPs + vCenterPx;
        if (rowF < 0.0f || rowF >= maxRow) continue;
        const int r0 = static_cast<int>(rowF);
        const float rf = rowF - static_cast<float>(r0);
        const std::size_t rOff0 = static_cast<std::size_t>(r0) * detCols + c0;
        const std::size_t rOff1 = rOff0 + detCols;
        const float v0 = filtProj[rOff0] * omCf + filtProj[rOff0 + 1] * cf;
        const float v1 = filtProj[rOff1] * omCf + filtProj[rOff1 + 1] * cf;
        recVol[static_cast<std::size_t>(iz) * sliceStride + xyOff] += (v0 * (1.0f - rf) + v1 * rf) * scale;
    }
}

// Multi-COR single-slice fused backprojection: evaluates M candidate CORs in ONE pass!
__global__ void kFusedBackprojectMultiCor(const float * __restrict__ filtProj,
                                          float * __restrict__ recVol,
                                          const float * __restrict__ candidateCors,
                                          int numCors,
                                          int detRows,
                                          int detCols,
                                          int nx,
                                          int ny,
                                          float xMin,
                                          float yMin,
                                          float zMm,
                                          float voxMm,
                                          float sod,
                                          float sdd,
                                          float invPsize,
                                          float invProjs, float vCenterPx,
                                          float cosT,
                                          float sinT,
                                          float sourceZ) {
    const int ix = blockIdx.x * blockDim.x + threadIdx.x;
    const int iy = blockIdx.y * blockDim.y + threadIdx.y;
    const int m = blockIdx.z;
    if (ix >= nx || iy >= ny || m >= numCors) return;

    const float X = xMin + (static_cast<float>(ix) + 0.5f) * voxMm;
    const float Y = yMin + (static_cast<float>(iy) + 0.5f) * voxMm;
    const float denom = sod - X * cosT - Y * sinT;
    if (denom <= 1e-3f) return;

    const float invDenom = 1.0f / denom;
    const float sddInvDenomInvPs = sdd * invDenom * invPsize;
    const float rowF = (zMm - sourceZ) * sddInvDenomInvPs + vCenterPx;
    const float maxRow = static_cast<float>(detRows - 1) - 1e-4f;
    if (rowF < 0.0f || rowF >= maxRow) return;

    const float colF = (-X * sinT + Y * cosT) * sddInvDenomInvPs + candidateCors[m];
    const float maxCol = static_cast<float>(detCols - 1) - 1e-4f;
    if (colF < 0.0f || colF >= maxCol) return;

    const int r0 = static_cast<int>(rowF);
    const float rf = rowF - static_cast<float>(r0);
    const int c0 = static_cast<int>(colF);
    const float cf = colF - static_cast<float>(c0);
    const float omCf = 1.0f - cf;

    const std::size_t rOff0 = static_cast<std::size_t>(r0) * detCols + c0;
    const std::size_t rOff1 = rOff0 + detCols;
    const float v0 = filtProj[rOff0] * omCf + filtProj[rOff0 + 1] * cf;
    const float v1 = filtProj[rOff1] * omCf + filtProj[rOff1 + 1] * cf;
    const float val = (v0 * (1.0f - rf) + v1 * rf) * (invDenom * invProjs);

    const std::size_t sliceStride = static_cast<std::size_t>(ny) * nx;
    recVol[static_cast<std::size_t>(m) * sliceStride + static_cast<std::size_t>(iy) * nx + ix] += val;
}

} // namespace

std::vector<CudaDeviceDesc> probeCudaDevices() {
    std::vector<CudaDeviceDesc> out;
    int count = 0;
    if (cudaGetDeviceCount(&count) != cudaSuccess || count <= 0) return out;
    int prevDev = 0;
    const bool hadDev = (cudaGetDevice(&prevDev) == cudaSuccess);

    for (int i = 0; i < count; ++i) {
        cudaDeviceProp prop{};
        if (cudaGetDeviceProperties(&prop, i) != cudaSuccess) continue;
        CudaDeviceDesc info;
        info.deviceId = i;
        info.name = prop.name;
        info.ccMajor = prop.major;
        info.ccMinor = prop.minor;
        info.totalVramBytes = static_cast<std::uint64_t>(prop.totalGlobalMem);
        if (cudaSetDevice(i) == cudaSuccess) {
            std::size_t freeB = 0, totB = 0;
            if (cudaMemGetInfo(&freeB, &totB) == cudaSuccess) {
                info.freeVramBytes = static_cast<std::uint64_t>(freeB);
                info.totalVramBytes = static_cast<std::uint64_t>(totB);
            }
        }
        out.push_back(std::move(info));
    }
    if (hadDev) cudaSetDevice(prevDev);
    return out;
}

std::uint64_t queryFreeVramBytes(int deviceId) {
    int prevDev = 0;
    const bool hadDev = (cudaGetDevice(&prevDev) == cudaSuccess);
    std::uint64_t freeVal = 0;
    if (cudaSetDevice(deviceId) == cudaSuccess) {
        std::size_t freeB = 0, totB = 0;
        if (cudaMemGetInfo(&freeB, &totB) == cudaSuccess) freeVal = static_cast<std::uint64_t>(freeB);
    }
    if (hadDev) cudaSetDevice(prevDev);
    return freeVal;
}

struct HelicalCudaSession::Impl {
    int devId = 0;
    int detRows = 0;
    int detCols = 0;
    int rebinRows = 0;
    int nFft = 0;
    int nComplex = 0;
    int nx = 0;
    int ny = 0;
    int nz = 0;
    CudaHelicalConfig cfg;
    double deltaS = 0.0;

    cudaStream_t stream = nullptr;
    cufftHandle planR2C = 0;
    cufftHandle planC2R = 0;
    bool hasPlans = false;

    float *hPinnedRaw = nullptr;
    float *dRaw = nullptr;
    float *dAir = nullptr;
    double *dDriftSum = nullptr;
    float *dProj[2] = {nullptr, nullptr};
    float *dDiff = nullptr;
    float *dFftReal = nullptr;
    cufftComplex *dFftSpec = nullptr;
    cufftComplex *dKernSpec = nullptr;
    float *dFilt = nullptr;
    float *dRec = nullptr;
    float *dCors = nullptr;
    int maxCors = 0;

    std::int32_t *dFwdIdx = nullptr;
    float *dFwdFrac = nullptr;
    std::int32_t *dRevIdx0 = nullptr;
    float *dRevFrac0 = nullptr;
    float *dTdMask = nullptr;
    float *dCoeffCol = nullptr;
    float *dCoeffRow = nullptr;
    float *dLenCorr = nullptr;

    void release() {
        cudaSetDevice(devId);
        if (hasPlans) {
            cufftDestroy(planR2C);
            cufftDestroy(planC2R);
            hasPlans = false;
        }
        auto freeDev = [](auto *&p) {
            if (p) {
                cudaFree(p);
                p = nullptr;
            }
        };
        if (hPinnedRaw) {
            cudaFreeHost(hPinnedRaw);
            hPinnedRaw = nullptr;
        }
        freeDev(dRaw);
        freeDev(dAir);
        freeDev(dDriftSum);
        freeDev(dProj[0]);
        freeDev(dProj[1]);
        freeDev(dDiff);
        freeDev(dFftReal);
        freeDev(dFftSpec);
        freeDev(dKernSpec);
        freeDev(dFilt);
        freeDev(dRec);
        freeDev(dCors);
        freeDev(dFwdIdx);
        freeDev(dFwdFrac);
        freeDev(dRevIdx0);
        freeDev(dRevFrac0);
        freeDev(dTdMask);
        freeDev(dCoeffCol);
        freeDev(dCoeffRow);
        freeDev(dLenCorr);
        if (stream) {
            cudaStreamDestroy(stream);
            stream = nullptr;
        }
    }

    bool runFilterPair(int prevSlot, int nextSlot, std::string *error) {
        const dim3 blk(16, 16);
        const dim3 grdDet((detCols + 15) / 16, (detRows + 15) / 16);
        kConstantDirDiff<<<grdDet, blk, 0, stream>>>(
            dProj[prevSlot], dProj[nextSlot], dCoeffCol, dCoeffRow, dLenCorr, detRows, detCols,
            static_cast<float>(0.25 / deltaS), static_cast<float>(0.25 / cfg.pixelSizeMm), dDiff);

        const dim3 grdFft((nFft + 15) / 16, (rebinRows + 15) / 16);
        kForwardRebinPad<<<grdFft, blk, 0, stream>>>(
            dDiff, dFwdIdx, dFwdFrac, detCols, rebinRows, nFft, dFftReal);

        cufftResult cr = cufftExecR2C(planR2C, dFftReal, dFftSpec);
        if (cr != CUFFT_SUCCESS) {
            if (error) *error = cufftErrStr(cr, "cufftExecR2C");
            return false;
        }

        const dim3 grdSpec((nComplex + 15) / 16, (rebinRows + 15) / 16);
        kComplexMulBroadcast<<<grdSpec, blk, 0, stream>>>(
            dFftSpec, dKernSpec, nComplex, rebinRows, 1.0f / static_cast<float>(nFft));

        cr = cufftExecC2R(planC2R, dFftSpec, dFftReal);
        if (cr != CUFFT_SUCCESS) {
            if (error) *error = cufftErrStr(cr, "cufftExecC2R");
            return false;
        }

        kReverseRebinTd<<<grdDet, blk, 0, stream>>>(
            dFftReal, dRevIdx0, dRevFrac0, dTdMask, detRows, detCols, nFft, dFilt);

        const cudaError_t e = cudaGetLastError();
        if (e != cudaSuccess) {
            if (error) *error = cudaErrStr(e, "runFilterPair");
            return false;
        }
        return true;
    }
};

HelicalCudaSession::HelicalCudaSession() : impl_(std::make_unique<Impl>()) {}
HelicalCudaSession::~HelicalCudaSession() {
    if (impl_) impl_->release();
}

int HelicalCudaSession::deviceId() const noexcept { return impl_->devId; }
int HelicalCudaSession::slabNz() const noexcept { return impl_->nz; }

bool HelicalCudaSession::initialize(int deviceId,
                                    const CudaHelicalConfig &cfg,
                                    const CudaKatsevichTables &tables,
                                    const float *airField,
                                    int slabNx,
                                    int slabNy,
                                    int slabNz,
                                    std::string *error) {
    impl_->release();
    impl_->devId = deviceId;
    impl_->cfg = cfg;
    impl_->detRows = cfg.detRows;
    impl_->detCols = cfg.detCols;
    impl_->rebinRows = cfg.rebinRows;
    impl_->nFft = cfg.nFft;
    impl_->nComplex = cfg.nFft / 2 + 1;
    impl_->deltaS = cfg.deltaS;
    impl_->nx = slabNx;
    impl_->ny = slabNy;
    impl_->nz = slabNz;

    cudaError_t e = cudaSetDevice(deviceId);
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "cudaSetDevice");
        return false;
    }
    e = cudaStreamCreate(&impl_->stream);
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "cudaStreamCreate");
        return false;
    }

    const std::size_t detCount = static_cast<std::size_t>(impl_->detRows) * impl_->detCols;
    const std::size_t rebCount = static_cast<std::size_t>(impl_->rebinRows) * impl_->detCols;
    const std::size_t dCount = static_cast<std::size_t>(impl_->detRows - 1) * (impl_->detCols - 1);
    const std::size_t volCount = static_cast<std::size_t>(slabNz) * slabNy * slabNx;

    auto alloc = [&](auto **ptr, std::size_t count, const char *name) -> bool {
        cudaError_t ce = cudaMalloc(reinterpret_cast<void **>(ptr), count * sizeof(**ptr));
        if (ce != cudaSuccess) {
            if (error) *error = cudaErrStr(ce, name);
            return false;
        }
        return true;
    };

    e = cudaMallocHost(reinterpret_cast<void **>(&impl_->hPinnedRaw), detCount * sizeof(float));
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "cudaMallocHost(raw)");
        return false;
    }

    if (!alloc(&impl_->dRaw, detCount, "dRaw") ||
        !alloc(&impl_->dAir, detCount, "dAir") ||
        !alloc(&impl_->dDriftSum, 1, "dDriftSum") ||
        !alloc(&impl_->dProj[0], detCount, "dProj0") ||
        !alloc(&impl_->dProj[1], detCount, "dProj1") ||
        !alloc(&impl_->dDiff, detCount, "dDiff") ||
        !alloc(&impl_->dFftReal, static_cast<std::size_t>(impl_->rebinRows) * impl_->nFft, "dFftReal") ||
        !alloc(&impl_->dFftSpec, static_cast<std::size_t>(impl_->rebinRows) * impl_->nComplex, "dFftSpec") ||
        !alloc(&impl_->dKernSpec, static_cast<std::size_t>(impl_->nComplex), "dKernSpec") ||
        !alloc(&impl_->dFilt, detCount, "dFilt") ||
        !alloc(&impl_->dRec, volCount, "dRec") ||
        !alloc(&impl_->dFwdIdx, rebCount, "dFwdIdx") ||
        !alloc(&impl_->dFwdFrac, rebCount, "dFwdFrac") ||
        !alloc(&impl_->dRevIdx0, detCount, "dRevIdx0") ||
        !alloc(&impl_->dRevFrac0, detCount, "dRevFrac0") ||
        !alloc(&impl_->dTdMask, detCount, "dTdMask") ||
        !alloc(&impl_->dCoeffCol, dCount, "dCoeffCol") ||
        !alloc(&impl_->dCoeffRow, dCount, "dCoeffRow") ||
        !alloc(&impl_->dLenCorr, dCount, "dLenCorr")) {
        impl_->release();
        return false;
    }

    auto upload = [&](auto *dst, const auto *src, std::size_t count) -> bool {
        cudaError_t ce = cudaMemcpyAsync(dst, src, count * sizeof(*dst), cudaMemcpyHostToDevice, impl_->stream);
        if (ce != cudaSuccess) {
            if (error) *error = cudaErrStr(ce, "upload");
            return false;
        }
        return true;
    };

    if (!upload(impl_->dAir, airField, detCount) ||
        !upload(impl_->dFwdIdx, tables.fwdIdx, rebCount) ||
        !upload(impl_->dFwdFrac, tables.fwdFrac, rebCount) ||
        !upload(impl_->dRevIdx0, tables.revIdx0, detCount) ||
        !upload(impl_->dRevFrac0, tables.revFrac0, detCount) ||
        !upload(impl_->dTdMask, tables.tdMask, detCount) ||
        !upload(impl_->dCoeffCol, tables.coeffCol, dCount) ||
        !upload(impl_->dCoeffRow, tables.coeffRow, dCount) ||
        !upload(impl_->dLenCorr, tables.lenCorr, dCount)) {
        impl_->release();
        return false;
    }

    // Build batched 1D cuFFT R2C / C2R plans across rebinRows
    int nArr[1] = {impl_->nFft};
    cufftResult cr = cufftPlanMany(&impl_->planR2C, 1, nArr, nullptr, 1, impl_->nFft, nullptr, 1,
                                   impl_->nComplex, CUFFT_R2C, impl_->rebinRows);
    if (cr != CUFFT_SUCCESS) {
        if (error) *error = cufftErrStr(cr, "cufftPlanMany(R2C)");
        impl_->release();
        return false;
    }
    cr = cufftPlanMany(&impl_->planC2R, 1, nArr, nullptr, 1, impl_->nComplex, nullptr, 1,
                       impl_->nFft, CUFFT_C2R, impl_->rebinRows);
    if (cr != CUFFT_SUCCESS) {
        cufftDestroy(impl_->planR2C);
        if (error) *error = cufftErrStr(cr, "cufftPlanMany(C2R)");
        impl_->release();
        return false;
    }
    impl_->hasPlans = true;
    cufftSetStream(impl_->planR2C, impl_->stream);
    cufftSetStream(impl_->planC2R, impl_->stream);

    // Precompute Hilbert kernel FFT on GPU
    std::vector<float> kernPad(static_cast<std::size_t>(impl_->nFft), 0.0f);
    std::memcpy(kernPad.data(), tables.hilbertKernel, static_cast<std::size_t>(tables.hilbertKernelLen) * sizeof(float));
    float *dKernPad = nullptr;
    cufftHandle kPlan = 0;
    if (cudaMalloc(reinterpret_cast<void **>(&dKernPad), kernPad.size() * sizeof(float)) != cudaSuccess ||
        cudaMemcpyAsync(dKernPad, kernPad.data(), kernPad.size() * sizeof(float), cudaMemcpyHostToDevice,
                        impl_->stream) != cudaSuccess ||
        cufftPlan1d(&kPlan, impl_->nFft, CUFFT_R2C, 1) != CUFFT_SUCCESS) {
        if (dKernPad) cudaFree(dKernPad);
        if (error) *error = "Failed to build Hilbert kernel FFT on GPU";
        impl_->release();
        return false;
    }
    cufftSetStream(kPlan, impl_->stream);
    cufftExecR2C(kPlan, dKernPad, impl_->dKernSpec);
    cudaStreamSynchronize(impl_->stream);
    cufftDestroy(kPlan);
    cudaFree(dKernPad);

    resetVolume();
    return true;
}

void HelicalCudaSession::resetVolume() {
    cudaSetDevice(impl_->devId);
    const std::size_t volBytes = static_cast<std::size_t>(impl_->nz) * impl_->ny * impl_->nx * sizeof(float);
    cudaMemsetAsync(impl_->dRec, 0, volBytes, impl_->stream);
}

bool HelicalCudaSession::uploadAndPreprocess(const float *hostRaw, int slot, std::string *error) {
    cudaSetDevice(impl_->devId);
    const int s = (slot & 1);
    const std::size_t detCount = static_cast<std::size_t>(impl_->detRows) * impl_->detCols;
    cudaStreamSynchronize(impl_->stream);
    std::memcpy(impl_->hPinnedRaw, hostRaw, detCount * sizeof(float));
    cudaError_t e = cudaMemcpyAsync(impl_->dRaw, impl_->hPinnedRaw, detCount * sizeof(float),
                                    cudaMemcpyHostToDevice, impl_->stream);
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "uploadRaw");
        return false;
    }

    int driftCount = 0;
    if (impl_->cfg.perViewAirDriftNorm) {
        const int bw = std::clamp(impl_->cfg.airBorderWidthPx, 4, impl_->detCols / 8);
        driftCount = impl_->detRows * bw * 2;
        cudaMemsetAsync(impl_->dDriftSum, 0, sizeof(double), impl_->stream);
        kAirDriftSum<<<64, 256, 0, impl_->stream>>>(
            impl_->dRaw, impl_->dAir, impl_->detRows, impl_->detCols, bw, impl_->dDriftSum);
    }

    const dim3 blk(16, 16);
    const dim3 grd((impl_->detCols + 15) / 16, (impl_->detRows + 15) / 16);
    const int vFlip = impl_->cfg.verticalFlip ? 1 : 0;
    const int hFlip = impl_->cfg.horizontalFlip ? 1 : 0;
    kPreprocessProjection<<<grd, blk, 0, impl_->stream>>>(
        impl_->dRaw, impl_->dAir, impl_->cfg.perViewAirDriftNorm ? impl_->dDriftSum : nullptr,
        driftCount, impl_->detRows, impl_->detCols, vFlip, hFlip,
        impl_->cfg.bhcEnabled ? 1 : 0, impl_->cfg.bhcC0, impl_->cfg.bhcC1, impl_->cfg.bhcC2,
        impl_->dProj[s]);

    e = cudaGetLastError();
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "kPreprocessProjection");
        return false;
    }
    return true;
}

bool HelicalCudaSession::filterAndBackprojectSlab(int prevSlot,
                                                  int nextSlot,
                                                  double angleRad,
                                                  double sourceZMm,
                                                  double xMinMm,
                                                  double yMinMm,
                                                  double zMinMm,
                                                  double voxMm,
                                                  double uCorPx,
                                                  std::string *error) {
    cudaSetDevice(impl_->devId);
    if (!impl_->runFilterPair(prevSlot & 1, nextSlot & 1, error)) return false;

    const dim3 blk(32, 8, 1);
    const int zTiles = (impl_->nz + 15) / 16;
    const dim3 grd((impl_->nx + 31) / 32, (impl_->ny + 7) / 8, zTiles);
    const float vCenter = (impl_->cfg.vCenterPx >= 0.0) ? static_cast<float>(impl_->cfg.vCenterPx)
                                                        : (0.5f * static_cast<float>(impl_->detRows - 1));
    kFusedBackprojectSlab<<<grd, blk, 0, impl_->stream>>>(
        impl_->dFilt, impl_->dRec, impl_->detRows, impl_->detCols, impl_->nx, impl_->ny, impl_->nz,
        static_cast<float>(xMinMm), static_cast<float>(yMinMm), static_cast<float>(zMinMm),
        static_cast<float>(voxMm), static_cast<float>(impl_->cfg.sodMm),
        static_cast<float>(impl_->cfg.sddMm), static_cast<float>(1.0 / impl_->cfg.pixelSizeMm),
        static_cast<float>(1.0 / static_cast<double>(std::max(1, impl_->cfg.projsPerTurn))),
        static_cast<float>(uCorPx), vCenter, static_cast<float>(std::cos(angleRad)),
        static_cast<float>(std::sin(angleRad)), static_cast<float>(sourceZMm));

    const cudaError_t e = cudaGetLastError();
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "kFusedBackprojectSlab");
        return false;
    }
    return true;
}

bool HelicalCudaSession::filterAndBackprojectMultiCor(int prevSlot,
                                                      int nextSlot,
                                                      double angleRad,
                                                      double sourceZMm,
                                                      double xMinMm,
                                                      double yMinMm,
                                                      double zMm,
                                                      double voxMm,
                                                      const std::vector<double> &candidateCorsPx,
                                                      std::string *error) {
    cudaSetDevice(impl_->devId);
    const int mCount = static_cast<int>(candidateCorsPx.size());
    if (mCount <= 0 || mCount > impl_->nz) {
        if (error) *error = "Invalid multi-COR candidate count";
        return false;
    }
    if (!impl_->runFilterPair(prevSlot & 1, nextSlot & 1, error)) return false;

    if (mCount > impl_->maxCors) {
        if (impl_->dCors) cudaFree(impl_->dCors);
        cudaError_t ce = cudaMalloc(reinterpret_cast<void **>(&impl_->dCors), static_cast<std::size_t>(mCount) * sizeof(float));
        if (ce != cudaSuccess) {
            if (error) *error = cudaErrStr(ce, "cudaMalloc(dCors)");
            return false;
        }
        impl_->maxCors = mCount;
    }
    std::vector<float> fCors(static_cast<std::size_t>(mCount));
    for (int i = 0; i < mCount; ++i) fCors[static_cast<std::size_t>(i)] = static_cast<float>(candidateCorsPx[static_cast<std::size_t>(i)]);
    const cudaError_t copyErr = cudaMemcpyAsync(
        impl_->dCors, fCors.data(), fCors.size() * sizeof(float), cudaMemcpyHostToDevice, impl_->stream);
    if (copyErr != cudaSuccess) {
        if (error) *error = cudaErrStr(copyErr, "cudaMemcpyAsync(dCors)");
        return false;
    }

    const dim3 blk(32, 8, 1);
    const dim3 grd((impl_->nx + 31) / 32, (impl_->ny + 7) / 8, mCount);
    const float vCenter = (impl_->cfg.vCenterPx >= 0.0) ? static_cast<float>(impl_->cfg.vCenterPx)
                                                        : (0.5f * static_cast<float>(impl_->detRows - 1));
    kFusedBackprojectMultiCor<<<grd, blk, 0, impl_->stream>>>(
        impl_->dFilt, impl_->dRec, impl_->dCors, mCount, impl_->detRows, impl_->detCols, impl_->nx, impl_->ny,
        static_cast<float>(xMinMm), static_cast<float>(yMinMm), static_cast<float>(zMm),
        static_cast<float>(voxMm), static_cast<float>(impl_->cfg.sodMm),
        static_cast<float>(impl_->cfg.sddMm), static_cast<float>(1.0 / impl_->cfg.pixelSizeMm),
        static_cast<float>(1.0 / static_cast<double>(std::max(1, impl_->cfg.projsPerTurn))), vCenter,
        static_cast<float>(std::cos(angleRad)), static_cast<float>(std::sin(angleRad)),
        static_cast<float>(sourceZMm));

    const cudaError_t e = cudaGetLastError();
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "kFusedBackprojectMultiCor");
        return false;
    }
    return true;
}

bool HelicalCudaSession::downloadVolume(float *hostDst, int nzToCopy, std::string *error) {
    return downloadVolumeSliceRange(hostDst, 0, nzToCopy, error);
}

bool HelicalCudaSession::downloadVolumeSliceRange(float *hostDst, int zStart, int nzToCopy, std::string *error) {
    cudaSetDevice(impl_->devId);
    const int z0 = std::clamp(zStart, 0, std::max(0, impl_->nz - 1));
    const int nCopy = std::clamp(nzToCopy, 1, impl_->nz - z0);
    const std::size_t sliceElems = static_cast<std::size_t>(impl_->ny) * static_cast<std::size_t>(impl_->nx);
    const std::size_t bytes = static_cast<std::size_t>(nCopy) * sliceElems * sizeof(float);
    const float *srcPtr = impl_->dRec + static_cast<std::size_t>(z0) * sliceElems;
    cudaError_t e = cudaMemcpyAsync(hostDst, srcPtr, bytes, cudaMemcpyDeviceToHost, impl_->stream);
    if (e == cudaSuccess) e = cudaStreamSynchronize(impl_->stream);
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "downloadVolumeSliceRange");
        return false;
    }
    return true;
}

bool HelicalCudaSession::debugFilterPair(const float *hostRaw0,
                                         const float *hostRaw1,
                                         std::vector<float> *outFiltered,
                                         std::string *error) {
    if (!uploadAndPreprocess(hostRaw0, 0, error)) return false;
    if (!uploadAndPreprocess(hostRaw1, 1, error)) return false;
    if (!impl_->runFilterPair(0, 1, error)) return false;
    const std::size_t count = static_cast<std::size_t>(impl_->detRows) * impl_->detCols;
    outFiltered->resize(count);
    cudaError_t e = cudaMemcpyAsync(outFiltered->data(), impl_->dFilt, count * sizeof(float),
                                    cudaMemcpyDeviceToHost, impl_->stream);
    if (e == cudaSuccess) e = cudaStreamSynchronize(impl_->stream);
    if (e != cudaSuccess) {
        if (error) *error = cudaErrStr(e, "debugFilterPair");
        return false;
    }
    return true;
}

} // namespace ct::helical::cuda
