#pragma once

#include "processing/ImageFilterFramework.h"

#include <QImage>
#include <QString>
#include <opencv2/core.hpp>

namespace ct::proc {

// ============================================================================
// ITK Deconvolution Restoration (strictly encapsulates ITK headers inside .cpp)
// ============================================================================

enum class DeconvMethod : int {
    Wiener = 0,
    RichardsonLucy = 1,
    Tikhonov = 2
};

enum class PsfKind : int {
    GaussianFocalSpot = 0,
    LinearMotion = 1,
    DiskDefocus = 2,
    ExternalImage = 3
};

struct DeconvolutionOptions {
    DeconvMethod method = DeconvMethod::RichardsonLucy;
    PsfKind psfKind = PsfKind::GaussianFocalSpot;
    double psfSigma = 1.6;          // Gaussian focal spot sigma (px)
    double motionLength = 9.0;      // Linear motion blur length (px)
    double motionAngleDeg = 0.0;    // Linear motion angle (deg)
    double diskRadius = 3.0;        // Disk defocus radius (px)
    double noiseVariance = 0.005;   // Wiener NSR / noise variance
    double tikhonovLambda = 0.01;   // Tikhonov regularization constant
    int rlIterations = 12;          // Richardson-Lucy iteration count
    QString externalPsfPath;        // Optional external PSF image path
};

FilterExecutionResult deconvolveImageItk(const cv::Mat &input,
                                         const DeconvolutionOptions &opts,
                                         const FilterExecutionContext &ctx = {});

// ============================================================================
// ITK v4 2D Image Registration (Translation / Rigid / Affine / B-Spline Deformable)
// ============================================================================

enum class RegistrationTransformKind : int {
    Translation = 0,
    RigidEuler2D = 1,
    Affine = 2,
    BSplineDeformable = 3
};

enum class RegistrationMetricKind : int {
    MattesMutualInformation = 0,
    MeanSquares = 1
};

enum class RegistrationComparisonKind : int {
    AlignedMoving = 0,
    AbsoluteDifference = 1,
    Checkerboard = 2,
    RedCyanOverlay = 3
};

struct RegistrationOptions {
    RegistrationTransformKind transform = RegistrationTransformKind::RigidEuler2D;
    RegistrationMetricKind metric = RegistrationMetricKind::MattesMutualInformation;
    int maxIterations = 120;
    int pyramidLevels = 3;
    int histogramBins = 32;
    double samplingPercentage = 0.25;
    int bsplineGridNodes = 6; // Interior mesh grid nodes per axis for B-Spline
};

struct RegistrationResult {
    bool ok = false;
    bool canceled = false;
    cv::Mat alignedMat;       // Resampled moving image in fixed image space (native 8U/16U)
    QImage alignedImage;
    double elapsedMs = 0.0;
    double finalMetricValue = 0.0;
    double shiftX = 0.0;
    double shiftY = 0.0;
    double rotationDeg = 0.0;
    QString transformSummary;
    QString summary;
    QString errorMessage;
};

RegistrationResult registerImagesItk(const cv::Mat &fixed,
                                     const cv::Mat &moving,
                                     const RegistrationOptions &opts,
                                     const FilterExecutionContext &ctx = {});

// Builds visual comparison (Difference / Checkerboard / Red-Cyan overlay) between fixed & aligned
QImage buildRegistrationComparison(const cv::Mat &fixed,
                                   const cv::Mat &aligned,
                                   RegistrationComparisonKind kind,
                                   int checkerCells = 8);

// Reports whether ITK backend is compiled into this binary
bool isItkBackendAvailable() noexcept;

// Sets ITK global max/default thread count once at runtime startup (no-op if ITK disabled)
void setItkGlobalThreadLimit(int maxThreads) noexcept;

} // namespace ct::proc
