#pragma once

#include "processing/ImageFilterFramework.h"

#include <QImage>
#include <QString>
#include <opencv2/core.hpp>

#include <vector>

namespace ct::proc {

// ============================================================================
// FFT Frequency-Domain Filtering (with Interactive 2D Spectrum & Symmetric Notch)
// ============================================================================

enum class FftFilterType : int {
    Lowpass = 0,
    Highpass = 1,
    Bandpass = 2,
    Bandstop = 3,
    NotchOnly = 4
};

enum class FftFilterProfile : int {
    Ideal = 0,
    Butterworth = 1,
    Gaussian = 2
};

// Frequency offset relative to centered DC (normalized to [-0.5, +0.5] of padded W/H)
struct FftNotchPoint {
    double uNorm = 0.0;      // Horizontal frequency offset from DC
    double vNorm = 0.0;      // Vertical frequency offset from DC
    double radiusNorm = 0.03;// Notch rejection radius (fraction of min(W,H))
};

struct FftFilterOptions {
    FftFilterType type = FftFilterType::Lowpass;
    FftFilterProfile profile = FftFilterProfile::Butterworth;
    double d0Norm = 0.25;          // Primary cutoff radius (0.01..0.70 of half-diagonal)
    double d1Norm = 0.45;          // Upper cutoff for bandpass/bandstop
    int butterworthOrder = 2;      // 1..8
    bool preserveDc = true;        // Keep DC component to avoid zero-mean black output
    std::vector<FftNotchPoint> notches;
};

struct FftSpectrumPreview {
    QImage magnitudeImage; // 8-bit shifted log-magnitude spectrum for interactive display
    int paddedWidth = 0;
    int paddedHeight = 0;
};

FftSpectrumPreview computeFftSpectrumPreview(const cv::Mat &src, bool logScale = true);

FilterExecutionResult applyFftFilter(const cv::Mat &input,
                                     const FftFilterOptions &opts,
                                     const FilterExecutionContext &ctx = {});

// ============================================================================
// HDR Image Fusion (Industrial 16-bit Multi-Exposure/kV + Mertens Exposure Fusion)
// ============================================================================

enum class HdrFusionMode : int {
    IndustrialLinear16Bit = 0, // Lossless 16-bit radiance weighted fusion
    MertensExposureFusion = 1  // OpenCV MergeMertens extended to preserve 8/16-bit
};

enum class HdrToneCurve : int {
    LinearStretch = 0,
    LogCompress = 1,
    Reinhard = 2,
    Drago = 3
};

struct HdrFusionOptions {
    HdrFusionMode mode = HdrFusionMode::IndustrialLinear16Bit;
    HdrToneCurve toneCurve = HdrToneCurve::LogCompress;
    std::vector<double> exposureWeights; // Optional explicit exposure times / relative kV-mAs
    double darkFloorNorm = 0.02;         // Pixels below this are down-weighted as dark noise
    double saturationCeilNorm = 0.96;    // Pixels above this are down-weighted as saturated
    double toneGamma = 1.0;
    double mertensContrastWeight = 1.0;
    double mertensExposureWeight = 1.0;
};

FilterExecutionResult fuseHdrImages(const std::vector<cv::Mat> &frames,
                                    const HdrFusionOptions &opts,
                                    const FilterExecutionContext &ctx = {});

// ============================================================================
// 2D Image Stitching (Industrial 16-bit Planar + OpenCV Stitcher SCANS/PANORAMA)
// ============================================================================

enum class StitchMode : int {
    Planar16BitHorizontal = 0, // 16-bit lossless row stitch (phase-corr / feature + multiband)
    Planar16BitVertical = 1,   // 16-bit lossless column stitch
    Planar16BitGrid = 2,       // 16-bit 2D grid stitch (row-major)
    OpenCvScans = 3,           // OpenCV cv::Stitcher(SCANS) affine planar stitcher
    OpenCvPanorama = 4         // OpenCV cv::Stitcher(PANORAMA) homography stitcher
};

enum class StitchBlendMode : int {
    Feather = 0,
    MultiBandLaplacian = 1
};

struct StitchOptions {
    StitchMode mode = StitchMode::Planar16BitHorizontal;
    StitchBlendMode blendMode = StitchBlendMode::MultiBandLaplacian;
    int gridCols = 2;              // Used in Planar16BitGrid
    double overlapHintRatio = 0.25;// Expected overlap fraction (0.05..0.80)
    bool gainCompensation = true;  // Equalize exposure/gain across overlapping tiles
    bool useManualStep = false;    // Bypass auto alignment and use mechanical step
    double manualStepX = 0.0;      // Pixel step X between adjacent columns
    double manualStepY = 0.0;      // Pixel step Y between adjacent rows
};

FilterExecutionResult stitchImages(const std::vector<cv::Mat> &frames,
                                   const StitchOptions &opts,
                                   const FilterExecutionContext &ctx = {});

} // namespace ct::proc
