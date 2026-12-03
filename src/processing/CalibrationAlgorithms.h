#pragma once

#include "processing/ImageFilterFramework.h"

#include <QString>
#include <opencv2/core.hpp>

#include <cstdint>
#include <memory>
#include <vector>

namespace ct::proc {

enum class FrameAverageMode : int {
    Mean = 0,
    Median = 1,
    TrimmedMean = 2
};

struct FrameAverageOptions {
    FrameAverageMode mode = FrameAverageMode::Mean;
    double trimRatio = 0.15; // Fraction trimmed from both low & high ends in TrimmedMean
};

enum class DefectRepairMode : int {
    NeighborMedian3x3 = 0,
    NeighborMedian5x5 = 1,
    DirectionalLineAware = 2
};

struct DefectDetectOptions {
    bool detectDeadPixels = true;       // Stuck at 0 or < deadRatio * flatMean
    bool detectHotPixels = true;        // Saturated or > hotSigma above dark mean
    bool detectLocalOutliers = true;    // Local 5x5 median residual > localSigma * MAD
    bool detectBadLines = true;         // Whole row/col with defect fraction >= badLineFraction
    double deadRatioOfFlat = 0.15;
    double hotDarkSigma = 6.0;
    double localResidualSigma = 6.0;
    double badLineFraction = 0.35;
};

struct CalibrationMapSet {
    cv::Size imageSize;
    int sourceDepth = CV_16U;

    cv::Mat darkMap32F;     // Master dark frame (CV_32FC1, native intensity units)
    cv::Mat flatMap32F;     // Master flat (air) frame (CV_32FC1, native intensity units)
    cv::Mat gainMap32F;     // Precomputed gain = targetMean / max(flat - dark, eps) (CV_32FC1)
    cv::Mat defectMask8U;   // Non-zero = defective pixel (CV_8UC1)

    double targetFlatMean = 0.0;
    int darkFrameCount = 0;
    int flatFrameCount = 0;
    int defectPixelCount = 0;
    int badRowCount = 0;
    int badColCount = 0;

    QString darkSourceLabel;
    QString flatSourceLabel;
    QString defectSourceLabel;

    bool hasDark() const noexcept { return !darkMap32F.empty(); }
    bool hasFlat() const noexcept { return !flatMap32F.empty() && !gainMap32F.empty(); }
    bool hasDefectMap() const noexcept { return !defectMask8U.empty(); }

    void rebuildGainMap(double explicitTargetMean = 0.0);
    void updateDefectCounts();
    void clear();
};

struct LiveCalibrationOptions {
    bool enableDark = false;
    bool enableFlat = false;
    bool enableDefect = false;
    DefectRepairMode defectRepairMode = DefectRepairMode::DirectionalLineAware;
};

// Multi-frame averaging (Mean / Median / TrimmedMean) preserving native 8U/16U depth
FilterExecutionResult computeMultiFrameAverage(
    const std::vector<cv::Mat> &frames,
    const FrameAverageOptions &opts,
    const FilterExecutionContext &ctx = {});

// Builds a CV_32FC1 master reference (Dark or Flat) from 1 or more frames
bool buildMasterReference32F(const std::vector<cv::Mat> &frames,
                             FrameAverageMode mode,
                             cv::Mat *out32F,
                             QString *error = nullptr,
                             const FilterExecutionContext &ctx = {},
                             double trimRatio = 0.15);

// Software dark-field subtraction: clamp(I - D, 0, maxVal)
cv::Mat applyDarkCorrection(const cv::Mat &src, const cv::Mat &dark32F);

// Software flat-field normalization: clamp((I - D) * gainMap, 0, maxVal)
cv::Mat applyFlatCorrection(const cv::Mat &src,
                            const cv::Mat &dark32F,
                            const cv::Mat &gainMap32F);

// Automatic defect pixel / bad row / bad column detection
cv::Mat detectDefectMap(const cv::Mat &dark32F,
                        const cv::Mat &flat32F,
                        const cv::Mat &singleImage,
                        const DefectDetectOptions &opts,
                        int *outBadRows = nullptr,
                        int *outBadCols = nullptr);

// Software bad-pixel & bad-line interpolation repair (8U & 16U lossless)
cv::Mat applyDefectCorrection(const cv::Mat &src,
                              const cv::Mat &defectMask8U,
                              DefectRepairMode mode = DefectRepairMode::DirectionalLineAware);

// Unified calibration pipeline (Dark -> Flat -> Defect) for offline & real-time live preview
cv::Mat applyCalibrationPipeline(const cv::Mat &src,
                                 const CalibrationMapSet &maps,
                                 const LiveCalibrationOptions &opts);

// Persistence for Defect Mask (.png / .tif) & Master Dark/Flat (.tif)
bool saveDefectMaskFile(const cv::Mat &mask8U, const QString &path, QString *error = nullptr);
bool loadDefectMaskFile(const QString &path, cv::Mat *outMask8U, QString *error = nullptr);

// Immutable versioned calibration map snapshot shared zero-copy with LivePreviewPipeline.
struct CalibrationSnapshot {
    std::uint64_t version = 0;
    std::shared_ptr<const CalibrationMapSet> maps;

    bool valid() const noexcept { return maps != nullptr; }
};

// Global shared calibration workspace state (accessible by CalibrationDialog,
// ImageWindow live-preview pipeline, and calibration filter recipes)
class CalibrationWorkspace final {
public:
    static CalibrationWorkspace &instance();

    // Immutable O(1) snapshot for real-time preview pipelines (NEVER clones matrices per frame!)
    CalibrationSnapshot snapshot() const;
    std::uint64_t version() const;

    // Legacy deep-copy accessor for mutating dialog workflows
    CalibrationMapSet maps() const;
    void setMaps(CalibrationMapSet maps);
    void clear();

private:
    CalibrationWorkspace();
    std::shared_ptr<const CalibrationMapSet> snapshot_;
    std::uint64_t version_ = 1;
};

} // namespace ct::proc
