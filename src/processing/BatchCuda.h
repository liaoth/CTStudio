#pragma once

#include <cstddef>
#include <cstdint>

namespace ct::proc::cuda {

struct DeviceInfo {
    bool available = false;
    char name[128]{};
    std::uint64_t totalVramBytes = 0;
    std::uint64_t freeVramBytes = 0;
    std::uint64_t budgetVramBytes = 0; // <= 60% of total & bounded by free
    int computeMajor = 0;
    int computeMinor = 0;
};

struct RangeStats {
    double minVal = 0.0;
    double maxVal = 0.0;
    std::uint64_t finiteCount = 0;
    std::uint64_t invalidCount = 0;
};

struct FftFilterParams {
    int mode = 0;      // 0=lowpass, 1=highpass, 2=bandpass, 3=bandstop, 4=notch
    int profile = 2;   // 0=ideal, 1=butterworth, 2=gaussian
    double cutoffLow = 0.05;
    double cutoffHigh = 0.35;
    int order = 2;
    double notchU = 0.0;
    double notchV = 0.0;
    double notchRadius = 0.05;
    bool preserveDc = true;
};

struct DeconvParams {
    int method = 0; // 0=Wiener, 1=Richardson-Lucy
    double psfSigma = 1.5;
    double noiseToSignal = 0.01;
    int iterations = 10;
};

struct MorphParams {
    int op = 0;       // 0=erode, 1=dilate, 2=open, 3=close, 4=gradient, 5=tophat, 6=blackhat
    int radius = 1;
    int shape = 0;    // 0=rect, 1=ellipse, 2=cross
};

// Query NVIDIA CUDA device & real-time VRAM telemetry (safe even if no GPU/CUDA build).
bool queryDeviceInfo(DeviceInfo *out) noexcept;

// Device-resident single-frame execution handle. Holds a float/double image on GPU
// across consecutive steps (ROI, calibration, denoise, enhance, morphology, FFT,
// deconv, range stats, and bit-depth conversion) with only 1 H2D + 1 D2H transfer.
class ResidentSession final {
public:
    ResidentSession() noexcept;
    ~ResidentSession() noexcept;
    ResidentSession(const ResidentSession &) = delete;
    ResidentSession &operator=(const ResidentSession &) = delete;

    // Upload float64 host plane to GPU (retains full double precision on device).
    int uploadF64(const double *hostSrc, int width, int height) noexcept;
    // Upload float32 host plane directly to GPU.
    int uploadF32(const float *hostSrc, int width, int height) noexcept;
    // Download current device plane as float64 or float32.
    int downloadF64(double *hostDst) noexcept;
    int downloadF32(float *hostDst) noexcept;

    int width() const noexcept { return width_; }
    int height() const noexcept { return height_; }
    bool isDoubleDomain() const noexcept { return isDouble_; }

    // Ensure current device buffer is in float32 (for filter ops) or float64 (for stats/mapping).
    int ensureF32() noexcept;
    int ensureF64() noexcept;

    // 1. ROI Crop directly in VRAM
    int crop(int x, int y, int w, int h) noexcept;

    // 2. Double-precision finite min/max/count reduction directly in VRAM
    int computeRange(RangeStats *out) noexcept;

    // 3. Calibration: dark subtraction, flat gain normalization, scatter offset, 3x3 defect median
    int calibrate(const float *darkHost,
                  const float *gainHost,
                  const std::uint8_t *defectMaskHost,
                  float scatterOffset,
                  bool clampNonNegative = false) noexcept;

    // 4. Denoising (reflect-101 border, IEEE-754 float32)
    int boxFilter(int radius) noexcept;
    int gaussianFilter(int radius, float sigma) noexcept;
    int bilateralFilter(int radius, float sigmaColor, float sigmaSpace) noexcept;

    // 5. Morphology (erode/dilate/open/close/gradient/tophat/blackhat)
    int morphology(const MorphParams &params) noexcept;

    // 6. Enhancement (invert, USM sharpen, background subtraction, multiscale DoG)
    int invert(float maxVal) noexcept;
    int usmSharpen(int radius, float sigma, float amount, float threshold) noexcept;
    int backgroundSubtract(int radius, float sigma, float strength) noexcept;
    int multiscaleEnhance(float sigmaFine, float sigmaCoarse, float fineGain, float coarseGain) noexcept;

    // 7. 2D Frequency-domain filter & deconvolution (cuFFT R2C / C2R)
    int fftFilter(const FftFilterParams &params) noexcept;
    int deconvolve(const DeconvParams &params) noexcept;

    // 8. Bit-depth linear mapping / round-and-clamp directly from VRAM to host output buffer
    // targetType: 0=UInt8, 1=UInt16, 2=Int16, 3=Float32, 4=Int8, 5=UInt24, 6=Int24, 7=UInt32, 8=Int32
    int mapAndDownload(int targetType,
                       int validBits,
                       bool mapped,
                       double low,
                       double high,
                       void *hostOutBytes,
                       std::uint64_t *clippedOut) noexcept;

private:
    int ensureCapacityBytes(std::size_t bytes) noexcept;
    int ensureBufBCapacityBytes(std::size_t bytes) noexcept;
    int ensureAuxCapacityBytes(std::size_t bytes) noexcept;
    void releaseDeviceBuffers() noexcept;

    void *stream_ = nullptr;
    void *dBufA_ = nullptr;
    void *dBufB_ = nullptr;
    void *dAux_ = nullptr;
    std::size_t capA_ = 0;
    std::size_t capB_ = 0;
    std::size_t capAux_ = 0;
    int width_ = 0;
    int height_ = 0;
    bool isDouble_ = false;
};

// Multi-frame GPU accumulator (frame average / temporal recursive filter in double VRAM)
class FrameAccumulator final {
public:
    FrameAccumulator() noexcept;
    ~FrameAccumulator() noexcept;
    FrameAccumulator(const FrameAccumulator &) = delete;
    FrameAccumulator &operator=(const FrameAccumulator &) = delete;

    int reset(int width, int height) noexcept;
    int addFrameF64(const double *hostFrame) noexcept;
    int finalizeAverageF64(double *hostOut) noexcept;
    int pushRecursiveF64(const double *hostFrame,
                         double alpha,
                         bool adaptiveMotion,
                         double motionThreshold,
                         double motionBoost,
                         double *hostOut) noexcept;

private:
    void release() noexcept;
    void *stream_ = nullptr;
    double *dAccum_ = nullptr;
    double *dTemp_ = nullptr;
    int width_ = 0;
    int height_ = 0;
    int frameCount_ = 0;
};

} // namespace ct::proc::cuda

// Legacy C entry point preserved for backward compatibility
extern "C" int ctCudaMap(const double *input, unsigned short *output, size_t n, double low, double high);
