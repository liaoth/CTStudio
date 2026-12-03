#include "processing/CalibrationAlgorithms.h"
#include "processing/CvQtBridge.h"
#include "io/CtImageCodec.h"

#include <opencv2/imgproc.hpp>

#include <QFileInfo>
#include <QImageWriter>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <numeric>
#include <vector>

namespace ct::proc {
namespace {

using Clock = std::chrono::steady_clock;

double elapsedMsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

std::mutex &workspaceMutex() {
    static std::mutex m;
    return m;
}

cv::Mat loadGrayMatFromPath(const QString &path, QString *error) {
    io::LoadedCtImage loaded;
    if (!io::loadCtImageFile(path, &loaded, error) || loaded.image.isNull()) {
        return {};
    }
    return qImageToCvMatCopy(loaded.image);
}

FilterExecutionResult finalizeCalibResult(const IImageFilterAlgorithm &algo,
                                          const cv::Mat &input,
                                          cv::Mat output,
                                          Clock::time_point t0,
                                          bool skipQImageCopy = false,
                                          const QString &summary = {}) {
    FilterExecutionResult res;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(input);
    res.sigmaAfter = estimateNoiseSigma(output);
    res.outputMat = std::move(output);
    if (!skipQImageCopy) {
        res.outputImage = cvMatToQImageCopy(res.outputMat);
    }
    res.ok = !res.outputMat.empty();
    res.summary = summary.isEmpty()
                      ? QStringLiteral("%1 · %2 ms").arg(algo.displayName()).arg(res.elapsedMs, 0, 'f', 1)
                      : summary;
    return res;
}

FilterExecutionResult calibError(const IImageFilterAlgorithm &algo, const QString &msg) {
    FilterExecutionResult res;
    res.ok = false;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.errorMessage = msg;
    return res;
}

} // namespace

// ============================================================================
// CalibrationMapSet helpers
// ============================================================================

void CalibrationMapSet::rebuildGainMap(double explicitTargetMean) {
    if (flatMap32F.empty()) {
        gainMap32F.release();
        targetFlatMean = 0.0;
        return;
    }
    cv::Mat net = flatMap32F.clone();
    if (!darkMap32F.empty() && darkMap32F.size() == flatMap32F.size()) {
        net -= darkMap32F;
    }

    // Compute robust median/mean of positive flat response (avoiding dead border/pixels)
    std::vector<float> samples;
    const int stepY = std::max(1, net.rows / 128);
    const int stepX = std::max(1, net.cols / 128);
    samples.reserve(static_cast<std::size_t>((net.rows / stepY + 1) * (net.cols / stepX + 1)));
    for (int y = 0; y < net.rows; y += stepY) {
        const float *row = net.ptr<float>(y);
        for (int x = 0; x < net.cols; x += stepX) {
            if (row[x] > 1.0f) samples.push_back(row[x]);
        }
    }
    double refMean = explicitTargetMean;
    if (refMean <= 1.0) {
        if (!samples.empty()) {
            const std::size_t mid = samples.size() / 2;
            std::nth_element(samples.begin(), samples.begin() + static_cast<std::ptrdiff_t>(mid), samples.end());
            refMean = static_cast<double>(samples[mid]);
        } else {
            refMean = std::max(1.0, cv::mean(net)[0]);
        }
    }
    targetFlatMean = refMean;

    const float floorVal = static_cast<float>(std::max(1.0, refMean * 0.05));
    cv::Mat denom;
    cv::max(net, floorVal, denom);
    cv::divide(refMean, denom, gainMap32F);
    // Clamp extreme gain multipliers to [0.05, 8.0] (use cv::max, NOT THRESH_TOZERO which zeroes <0.05!)
    cv::min(gainMap32F, 8.0f, gainMap32F);
    cv::max(gainMap32F, 0.05f, gainMap32F);
}

void CalibrationMapSet::updateDefectCounts() {
    defectPixelCount = 0;
    badRowCount = 0;
    badColCount = 0;
    if (defectMask8U.empty()) return;
    defectPixelCount = cv::countNonZero(defectMask8U);
    for (int y = 0; y < defectMask8U.rows; ++y) {
        if (cv::countNonZero(defectMask8U.row(y)) >= static_cast<int>(defectMask8U.cols * 0.8)) {
            ++badRowCount;
        }
    }
    for (int x = 0; x < defectMask8U.cols; ++x) {
        if (cv::countNonZero(defectMask8U.col(x)) >= static_cast<int>(defectMask8U.rows * 0.8)) {
            ++badColCount;
        }
    }
}

void CalibrationMapSet::clear() {
    imageSize = {};
    darkMap32F.release();
    flatMap32F.release();
    gainMap32F.release();
    defectMask8U.release();
    targetFlatMean = 0.0;
    darkFrameCount = 0;
    flatFrameCount = 0;
    defectPixelCount = 0;
    badRowCount = 0;
    badColCount = 0;
    darkSourceLabel.clear();
    flatSourceLabel.clear();
    defectSourceLabel.clear();
}

CalibrationWorkspace::CalibrationWorkspace()
    : snapshot_(std::make_shared<const CalibrationMapSet>()) {}

CalibrationWorkspace &CalibrationWorkspace::instance() {
    static CalibrationWorkspace ws;
    return ws;
}

CalibrationSnapshot CalibrationWorkspace::snapshot() const {
    std::lock_guard<std::mutex> lock(workspaceMutex());
    return CalibrationSnapshot{version_, snapshot_};
}

std::uint64_t CalibrationWorkspace::version() const {
    std::lock_guard<std::mutex> lock(workspaceMutex());
    return version_;
}

CalibrationMapSet CalibrationWorkspace::maps() const {
    std::shared_ptr<const CalibrationMapSet> snap;
    {
        std::lock_guard<std::mutex> lock(workspaceMutex());
        snap = snapshot_;
    }
    if (!snap) return {};
    CalibrationMapSet copy = *snap;
    if (!snap->darkMap32F.empty()) copy.darkMap32F = snap->darkMap32F.clone();
    if (!snap->flatMap32F.empty()) copy.flatMap32F = snap->flatMap32F.clone();
    if (!snap->gainMap32F.empty()) copy.gainMap32F = snap->gainMap32F.clone();
    if (!snap->defectMask8U.empty()) copy.defectMask8U = snap->defectMask8U.clone();
    return copy;
}

void CalibrationWorkspace::setMaps(CalibrationMapSet maps) {
    (void)setMapsIfVersion(std::move(maps), 0);
}

bool CalibrationWorkspace::setMapsIfVersion(CalibrationMapSet maps,
                                            std::uint64_t expectedVersion) {
    // Deep-clone once into an immutable snapshot so readers never mutate or clone per frame
    auto immutable = std::make_shared<CalibrationMapSet>(std::move(maps));
    if (!immutable->darkMap32F.empty()) immutable->darkMap32F = immutable->darkMap32F.clone();
    if (!immutable->flatMap32F.empty()) immutable->flatMap32F = immutable->flatMap32F.clone();
    if (!immutable->gainMap32F.empty()) immutable->gainMap32F = immutable->gainMap32F.clone();
    if (!immutable->defectMask8U.empty()) immutable->defectMask8U = immutable->defectMask8U.clone();
    std::lock_guard<std::mutex> lock(workspaceMutex());
    if (expectedVersion != 0 && version_ != expectedVersion) return false;
    snapshot_ = std::move(immutable);
    ++version_;
    ++epoch_;
    return true;
}

void CalibrationWorkspace::clear() {
    auto emptySnap = std::make_shared<const CalibrationMapSet>();
    std::lock_guard<std::mutex> lock(workspaceMutex());
    snapshot_ = std::move(emptySnap);
    ++version_;
    ++epoch_;
}

CalibrationReferenceRequest CalibrationWorkspace::beginReferenceUpdate(CalibrationReferenceKind kind) {
    std::lock_guard<std::mutex> lock(workspaceMutex());
    const auto index = static_cast<std::size_t>(kind);
    return {kind, epoch_, ++referenceSerials_.at(index)};
}

bool CalibrationWorkspace::commitReferenceUpdate(const CalibrationReferenceRequest &request,
                                                const CalibrationReference &reference,
                                                double targetMean,
                                                const FilterExecutionContext &ctx) {
    if (reference.pixels32F.empty() || reference.pixels32F.type() != CV_32FC1 ||
        reference.frameCount <= 0) return false;
    const auto index = static_cast<std::size_t>(request.kind);
    // Own the new reference; existing snapshot matrices remain shared/read-only.
    const cv::Mat pixels = reference.pixels32F.clone();
    for (;;) {
        std::shared_ptr<const CalibrationMapSet> base;
        std::uint64_t baseVersion = 0;
        {
            std::lock_guard<std::mutex> lock(workspaceMutex());
            if (ctx.isCanceled() || request.epoch != epoch_ ||
                request.serial != referenceSerials_.at(index)) return false;
            base = snapshot_;
            baseVersion = version_;
        }
        auto updated = std::make_shared<CalibrationMapSet>(*base);
        updated->imageSize = pixels.size();
        updated->sourceDepth = reference.sourceDepth;
        if (request.kind == CalibrationReferenceKind::Dark) {
            updated->darkMap32F = pixels;
            updated->darkFrameCount = reference.frameCount;
            updated->darkSourceLabel = reference.sourceLabel;
        } else {
            updated->flatMap32F = pixels;
            updated->flatFrameCount = reference.frameCount;
            updated->flatSourceLabel = reference.sourceLabel;
        }
        // cv::divide may reuse its output allocation: detach from the old gain
        // before rebuilding, so live readers of older snapshots never see writes.
        updated->gainMap32F.release();
        if (!updated->flatMap32F.empty()) updated->rebuildGainMap(targetMean);
        {
            std::lock_guard<std::mutex> lock(workspaceMutex());
            if (ctx.isCanceled() || request.epoch != epoch_ ||
                request.serial != referenceSerials_.at(index)) return false;
            if (version_ != baseVersion) continue; // Rebase on an independent edit.
            snapshot_ = std::move(updated);
            ++version_;
            return true;
        }
    }
}

CalibrationDefectRequest CalibrationWorkspace::beginDefectUpdate() {
    std::lock_guard<std::mutex> lock(workspaceMutex());
    return {epoch_, ++defectSerial_};
}

bool CalibrationWorkspace::commitDefectUpdate(const CalibrationDefectRequest &request,
                                              const cv::Mat &defectMask8U,
                                              const QString &sourceLabel,
                                              const FilterExecutionContext &ctx) {
    if (defectMask8U.empty() || defectMask8U.type() != CV_8UC1) return false;
    CalibrationMapSet defectStats;
    defectStats.defectMask8U = defectMask8U.clone();
    defectStats.updateDefectCounts();

    std::lock_guard<std::mutex> lock(workspaceMutex());
    if (ctx.isCanceled() || request.epoch != epoch_ ||
        request.serial != defectSerial_) {
        return false;
    }
    auto updated = std::make_shared<CalibrationMapSet>(*snapshot_);
    if (updated->imageSize.empty()) {
        updated->imageSize = defectStats.defectMask8U.size();
    }
    updated->defectMask8U = std::move(defectStats.defectMask8U);
    updated->defectSourceLabel = sourceLabel;
    updated->defectPixelCount = defectStats.defectPixelCount;
    updated->badRowCount = defectStats.badRowCount;
    updated->badColCount = defectStats.badColCount;
    snapshot_ = std::move(updated);
    ++version_;
    return true;
}

bool CalibrationWorkspace::setDefectMap(const cv::Mat &defectMask8U,
                                        const QString &sourceLabel) {
    if (defectMask8U.empty() || defectMask8U.type() != CV_8UC1) return false;
    const auto request = beginDefectUpdate();
    return commitDefectUpdate(request, defectMask8U, sourceLabel);
}

// ============================================================================
// Multi-Frame Averaging & Master Reference Synthesis
// ============================================================================

bool buildMasterReference32F(const std::vector<cv::Mat> &frames,
                             FrameAverageMode mode,
                             cv::Mat *out32F,
                             QString *error,
                             const FilterExecutionContext &ctx,
                             double trimRatio) {
    if (!out32F || frames.empty() || frames.front().empty()) {
        if (error) *error = QStringLiteral("输入图像序列为空");
        return false;
    }
    const cv::Size sz = frames.front().size();
    const int depth = frames.front().depth();
    std::vector<cv::Mat> valid;
    valid.reserve(frames.size());
    for (const auto &f : frames) {
        if (!f.empty() && f.size() == sz && f.depth() == depth) {
            valid.push_back(f);
        }
    }
    if (valid.empty()) {
        if (error) *error = QStringLiteral("没有有效同尺寸图像帧");
        return false;
    }
    if (valid.size() == 1 || mode == FrameAverageMode::Mean) {
        cv::Mat acc = cv::Mat::zeros(sz, CV_64F);
        for (std::size_t i = 0; i < valid.size(); ++i) {
            if (ctx.isCanceled()) {
                if (error) *error = QStringLiteral("操作已取消");
                return false;
            }
            cv::Mat f64;
            valid[i].convertTo(f64, CV_64F);
            sanitizeNonFinite(f64, 0.0);
            acc += f64;
            ctx.reportProgress(static_cast<int>(((i + 1) * 90) / valid.size()));
        }
        acc /= static_cast<double>(valid.size());
        acc.convertTo(*out32F, CV_32F);
        ctx.reportProgress(100);
        return true;
    }

    // Per-pixel Median or Trimmed Mean across frame stack (supports 8U, 16U, and 32F!)
    const std::size_t n = valid.size();
    const double clampedTrim = std::clamp(trimRatio, 0.0, 0.45);
    const std::size_t trim =
        (mode == FrameAverageMode::TrimmedMean && n >= 4 && clampedTrim > 0.0)
            ? std::max<std::size_t>(1, static_cast<std::size_t>(std::floor(n * clampedTrim)))
            : 0;
    cv::Mat out(sz, CV_32FC1);
    std::vector<float> buf(n);
    for (int y = 0; y < sz.height; ++y) {
        if (ctx.isCanceled()) {
            if (error) *error = QStringLiteral("操作已取消");
            return false;
        }
        float *dstRow = out.ptr<float>(y);
        for (int x = 0; x < sz.width; ++x) {
            if (depth == CV_16U) {
                for (std::size_t i = 0; i < n; ++i) {
                    buf[i] = static_cast<float>(valid[i].ptr<std::uint16_t>(y)[x]);
                }
            } else if (depth == CV_32F) {
                for (std::size_t i = 0; i < n; ++i) {
                    const float fv = valid[i].ptr<float>(y)[x];
                    buf[i] = std::isfinite(fv) ? fv : 0.0f;
                }
            } else {
                for (std::size_t i = 0; i < n; ++i) {
                    buf[i] = static_cast<float>(valid[i].ptr<std::uint8_t>(y)[x]);
                }
            }
            if (mode == FrameAverageMode::Median) {
                const std::size_t mid = n / 2;
                std::nth_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(mid), buf.end());
                float val = buf[mid];
                if ((n & 1u) == 0u) {
                    const float prevMax = *std::max_element(buf.begin(), buf.begin() + static_cast<std::ptrdiff_t>(mid));
                    val = 0.5f * (val + prevMax);
                }
                dstRow[x] = val;
            } else {
                std::sort(buf.begin(), buf.end());
                double sum = 0.0;
                const std::size_t lo = std::min(trim, (n - 1) / 2);
                const std::size_t hi = n - lo;
                for (std::size_t k = lo; k < hi; ++k) sum += buf[k];
                dstRow[x] = static_cast<float>(sum / static_cast<double>(std::max<std::size_t>(1, hi - lo)));
            }
        }
        if ((y & 15) == 0) {
            ctx.reportProgress(static_cast<int>(((y + 1) * 95) / std::max(1, sz.height)));
        }
    }
    *out32F = std::move(out);
    ctx.reportProgress(100);
    return true;
}

FilterExecutionResult computeMultiFrameAverage(const std::vector<cv::Mat> &frames,
                                               const FrameAverageOptions &opts,
                                               const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("calib.frame_average");
    res.algorithmName = QStringLiteral("多帧平均");
    if (frames.empty() || frames.front().empty()) {
        res.errorMessage = QStringLiteral("多帧序列为空");
        return res;
    }
    cv::Mat avg32;
    QString err;
    if (!buildMasterReference32F(frames, opts.mode, &avg32, &err, ctx, opts.trimRatio)) {
        res.canceled = ctx.isCanceled();
        res.errorMessage = err;
        return res;
    }
    const double maxVal = dynamicRangeMax(frames.front());
    cv::threshold(avg32, avg32, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(avg32, avg32, maxVal, maxVal, cv::THRESH_TRUNC);
    avg32.convertTo(res.outputMat, frames.front().depth());
    res.outputImage = cvMatToQImageCopy(res.outputMat);
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(frames.front());
    res.sigmaAfter = estimateNoiseSigma(res.outputMat);
    res.ok = !res.outputMat.empty();
    const QString modeName = opts.mode == FrameAverageMode::Median
                                 ? QStringLiteral("中值")
                                 : (opts.mode == FrameAverageMode::TrimmedMean
                                        ? QStringLiteral("截尾平均")
                                        : QStringLiteral("算术平均"));
    res.summary = QStringLiteral("多帧%1（%2 帧）· %3 ms · σ: %4 → %5")
                      .arg(modeName)
                      .arg(frames.size())
                      .arg(res.elapsedMs, 0, 'f', 1)
                      .arg(res.sigmaBefore, 0, 'f', 1)
                      .arg(res.sigmaAfter, 0, 'f', 1);
    return res;
}

// ============================================================================
// Dark / Flat / Defect Correction Core
// ============================================================================

cv::Mat applyDarkCorrection(const cv::Mat &src, const cv::Mat &dark32F) {
    if (src.empty() || dark32F.empty() || dark32F.size() != src.size()) {
        return src.clone();
    }
    if (src.depth() == CV_16U && dark32F.type() == CV_32FC1) {
        cv::Mat out(src.size(), CV_16UC1);
        const int rows = src.rows;
        const int cols = src.cols;
        const int numStripes = (rows * cols >= 65536)
                                   ? std::max(1, std::min(rows, cv::getNumThreads() * 2))
                                   : 1;
        const int rowsPerStripe = (rows + numStripes - 1) / numStripes;
        cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
            for (int s = range.start; s < range.end; ++s) {
                const int y0 = s * rowsPerStripe;
                const int y1 = std::min(rows, y0 + rowsPerStripe);
                for (int y = y0; y < y1; ++y) {
                    const auto *inRow = src.ptr<std::uint16_t>(y);
                    const auto *dRow = dark32F.ptr<float>(y);
                    auto *oRow = out.ptr<std::uint16_t>(y);
                    for (int x = 0; x < cols; ++x) {
                        const float v = std::clamp(static_cast<float>(inRow[x]) - dRow[x], 0.0f, 65535.0f);
                        oRow[x] = cv::saturate_cast<std::uint16_t>(v);
                    }
                }
            }
        });
        return out;
    }
    const double maxVal = dynamicRangeMax(src);
    cv::Mat f32;
    src.convertTo(f32, CV_32F);
    f32 -= dark32F;
    cv::threshold(f32, f32, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(f32, f32, maxVal, maxVal, cv::THRESH_TRUNC);
    cv::Mat out;
    f32.convertTo(out, src.depth());
    return out;
}

cv::Mat applyFlatCorrection(const cv::Mat &src,
                            const cv::Mat &dark32F,
                            const cv::Mat &gainMap32F) {
    if (src.empty() || gainMap32F.empty() || gainMap32F.size() != src.size()) {
        return src.clone();
    }
    if (src.depth() == CV_16U && gainMap32F.type() == CV_32FC1) {
        const bool hasDark = (!dark32F.empty() && dark32F.size() == src.size() && dark32F.type() == CV_32FC1);
        cv::Mat out(src.size(), CV_16UC1);
        const int rows = src.rows;
        const int cols = src.cols;
        const int numStripes = (rows * cols >= 65536)
                                   ? std::max(1, std::min(rows, cv::getNumThreads() * 2))
                                   : 1;
        const int rowsPerStripe = (rows + numStripes - 1) / numStripes;
        cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
            for (int s = range.start; s < range.end; ++s) {
                const int y0 = s * rowsPerStripe;
                const int y1 = std::min(rows, y0 + rowsPerStripe);
                for (int y = y0; y < y1; ++y) {
                    const auto *inRow = src.ptr<std::uint16_t>(y);
                    const auto *dRow = hasDark ? dark32F.ptr<float>(y) : nullptr;
                    const auto *gRow = gainMap32F.ptr<float>(y);
                    auto *oRow = out.ptr<std::uint16_t>(y);
                    for (int x = 0; x < cols; ++x) {
                        float v = static_cast<float>(inRow[x]);
                        if (dRow) v = std::max(0.0f, v - dRow[x]);
                        v = std::clamp(v * gRow[x], 0.0f, 65535.0f);
                        oRow[x] = cv::saturate_cast<std::uint16_t>(v);
                    }
                }
            }
        });
        return out;
    }
    const double maxVal = dynamicRangeMax(src);
    cv::Mat f32;
    src.convertTo(f32, CV_32F);
    if (!dark32F.empty() && dark32F.size() == src.size()) {
        f32 -= dark32F;
        cv::threshold(f32, f32, 0.0, 0.0, cv::THRESH_TOZERO);
    }
    f32 = f32.mul(gainMap32F);
    cv::threshold(f32, f32, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(f32, f32, maxVal, maxVal, cv::THRESH_TRUNC);
    cv::Mat out;
    f32.convertTo(out, src.depth());
    return out;
}

cv::Mat detectDefectMap(const cv::Mat &dark32F,
                        const cv::Mat &flat32F,
                        const cv::Mat &singleImage,
                        const DefectDetectOptions &opts,
                        int *outBadRows,
                        int *outBadCols) {
    cv::Size sz;
    if (!flat32F.empty()) sz = flat32F.size();
    else if (!dark32F.empty()) sz = dark32F.size();
    else if (!singleImage.empty()) sz = singleImage.size();
    else return {};

    cv::Mat mask = cv::Mat::zeros(sz, CV_8UC1);

    // 1. Dark-field hot pixel detection
    if (opts.detectHotPixels && !dark32F.empty() && dark32F.size() == sz) {
        cv::Scalar meanS, stdS;
        cv::meanStdDev(dark32F, meanS, stdS);
        const double thresh = meanS[0] + std::max(5.0, opts.hotDarkSigma * std::max(1.0, stdS[0]));
        cv::Mat hot;
        cv::compare(dark32F, thresh, hot, cv::CMP_GT);
        cv::bitwise_or(mask, hot, mask);
    }

    // 2. Flat-field dead/low-response & saturated pixel detection
    if (!flat32F.empty() && flat32F.size() == sz) {
        cv::Mat netFlat = flat32F.clone();
        if (!dark32F.empty() && dark32F.size() == sz) {
            netFlat -= dark32F;
        }
        const double meanVal = std::max(1.0, cv::mean(netFlat)[0]);
        if (opts.detectDeadPixels) {
            cv::Mat dead;
            cv::compare(netFlat, meanVal * std::clamp(opts.deadRatioOfFlat, 0.01, 0.8), dead, cv::CMP_LT);
            cv::bitwise_or(mask, dead, mask);
        }
        if (opts.detectLocalOutliers) {
            cv::Mat med;
            cv::medianBlur(netFlat, med, 5);
            cv::Mat diff = cv::abs(netFlat - med);
            cv::Scalar dMean, dStd;
            cv::meanStdDev(diff, dMean, dStd);
            const double thresh = dMean[0] + std::max(10.0, opts.localResidualSigma * std::max(1.0, dStd[0]));
            cv::Mat outl;
            cv::compare(diff, thresh, outl, cv::CMP_GT);
            cv::bitwise_or(mask, outl, mask);
        }
    }

    // 3. Single-image local outlier / stuck-0 / saturated detection
    if (!singleImage.empty() && singleImage.size() == sz) {
        cv::Mat f32;
        singleImage.convertTo(f32, CV_32F);
        const double maxVal = dynamicRangeMax(singleImage);
        if (opts.detectDeadPixels) {
            cv::Mat zeros;
            cv::compare(f32, 0.5, zeros, cv::CMP_LT);
            cv::bitwise_or(mask, zeros, mask);
        }
        if (opts.detectHotPixels) {
            cv::Mat sat;
            cv::compare(f32, maxVal - 0.5, sat, cv::CMP_GT);
            cv::bitwise_or(mask, sat, mask);
        }
        if (opts.detectLocalOutliers) {
            cv::Mat med;
            cv::medianBlur(f32, med, 5);
            cv::Mat diff = cv::abs(f32 - med);
            // Robust MAD threshold
            std::vector<float> vals;
            const int sy = std::max(1, diff.rows / 128);
            const int sx = std::max(1, diff.cols / 128);
            for (int y = 0; y < diff.rows; y += sy) {
                const float *r = diff.ptr<float>(y);
                for (int x = 0; x < diff.cols; x += sx) vals.push_back(r[x]);
            }
            double mad = 1.0;
            if (!vals.empty()) {
                const std::size_t mid = vals.size() / 2;
                std::nth_element(vals.begin(), vals.begin() + static_cast<std::ptrdiff_t>(mid), vals.end());
                mad = std::max(1.0, static_cast<double>(vals[mid]) / 0.67448975);
            }
            const double thresh = std::max(maxVal * 0.015, opts.localResidualSigma * mad);
            cv::Mat outl;
            cv::compare(diff, thresh, outl, cv::CMP_GT);
            cv::bitwise_or(mask, outl, mask);
        }
    }

    // 4. Whole bad row / bad column promotion
    int badRows = 0;
    int badCols = 0;
    if (opts.detectBadLines) {
        const double frac = std::clamp(opts.badLineFraction, 0.10, 0.95);
        std::vector<int> rowsToFlag;
        std::vector<int> colsToFlag;
        for (int y = 0; y < mask.rows; ++y) {
            if (cv::countNonZero(mask.row(y)) >= static_cast<int>(mask.cols * frac)) {
                rowsToFlag.push_back(y);
            }
        }
        for (int x = 0; x < mask.cols; ++x) {
            if (cv::countNonZero(mask.col(x)) >= static_cast<int>(mask.rows * frac)) {
                colsToFlag.push_back(x);
            }
        }
        for (int y : rowsToFlag) {
            mask.row(y).setTo(255);
            ++badRows;
        }
        for (int x : colsToFlag) {
            mask.col(x).setTo(255);
            ++badCols;
        }
    }
    if (outBadRows) *outBadRows = badRows;
    if (outBadCols) *outBadCols = badCols;
    return mask;
}

cv::Mat applyDefectCorrection(const cv::Mat &src,
                              const cv::Mat &defectMask8U,
                              DefectRepairMode mode) {
    if (src.empty() || defectMask8U.empty() || defectMask8U.size() != src.size()) {
        return src.clone();
    }
    cv::Mat out = src.clone();
    const int radius = (mode == DefectRepairMode::NeighborMedian5x5) ? 2 : 1;

    // Identify whole bad rows/cols for directional interpolation
    std::vector<bool> isBadRow(static_cast<std::size_t>(src.rows), false);
    std::vector<bool> isBadCol(static_cast<std::size_t>(src.cols), false);
    if (mode == DefectRepairMode::DirectionalLineAware) {
        for (int y = 0; y < src.rows; ++y) {
            if (cv::countNonZero(defectMask8U.row(y)) >= static_cast<int>(src.cols * 0.75)) {
                isBadRow[static_cast<std::size_t>(y)] = true;
            }
        }
        for (int x = 0; x < src.cols; ++x) {
            if (cv::countNonZero(defectMask8U.col(x)) >= static_cast<int>(src.rows * 0.75)) {
                isBadCol[static_cast<std::size_t>(x)] = true;
            }
        }
    }

    auto readVal = [&](int y, int x) -> double {
        if (src.depth() == CV_16U) {
            return static_cast<double>(src.ptr<std::uint16_t>(y)[x]);
        }
        if (src.depth() == CV_32F) {
            const float fv = src.ptr<float>(y)[x];
            return std::isfinite(fv) ? static_cast<double>(fv) : 0.0;
        }
        return static_cast<double>(src.ptr<std::uint8_t>(y)[x]);
    };
    auto writeVal = [&](int y, int x, double v) {
        if (src.depth() == CV_16U) {
            out.ptr<std::uint16_t>(y)[x] =
                static_cast<std::uint16_t>(std::clamp(std::lround(v), 0L, 65535L));
        } else if (src.depth() == CV_32F) {
            out.ptr<float>(y)[x] = std::isfinite(v) ? static_cast<float>(v) : 0.0f;
        } else {
            out.ptr<std::uint8_t>(y)[x] =
                static_cast<std::uint8_t>(std::clamp(std::lround(v), 0L, 255L));
        }
    };

    std::vector<double> neigh;
    neigh.reserve(32);

    for (int y = 0; y < src.rows; ++y) {
        const auto *mRow = defectMask8U.ptr<std::uint8_t>(y);
        for (int x = 0; x < src.cols; ++x) {
            if (mRow[x] == 0) continue;

            // Directional interpolation for whole bad rows (interpolate vertically)
            if (mode == DefectRepairMode::DirectionalLineAware &&
                isBadRow[static_cast<std::size_t>(y)] &&
                !isBadCol[static_cast<std::size_t>(x)]) {
                int yUp = y - 1;
                while (yUp >= 0 && defectMask8U.ptr<std::uint8_t>(yUp)[x] != 0) --yUp;
                int yDn = y + 1;
                while (yDn < src.rows && defectMask8U.ptr<std::uint8_t>(yDn)[x] != 0) ++yDn;
                if (yUp >= 0 && yDn < src.rows) {
                    const double t = static_cast<double>(y - yUp) / static_cast<double>(yDn - yUp);
                    writeVal(y, x, readVal(yUp, x) * (1.0 - t) + readVal(yDn, x) * t);
                    continue;
                }
                if (yUp >= 0) { writeVal(y, x, readVal(yUp, x)); continue; }
                if (yDn < src.rows) { writeVal(y, x, readVal(yDn, x)); continue; }
            }

            // Directional interpolation for whole bad cols (interpolate horizontally)
            if (mode == DefectRepairMode::DirectionalLineAware &&
                isBadCol[static_cast<std::size_t>(x)] &&
                !isBadRow[static_cast<std::size_t>(y)]) {
                int xL = x - 1;
                while (xL >= 0 && defectMask8U.ptr<std::uint8_t>(y)[xL] != 0) --xL;
                int xR = x + 1;
                while (xR < src.cols && defectMask8U.ptr<std::uint8_t>(y)[xR] != 0) ++xR;
                if (xL >= 0 && xR < src.cols) {
                    const double t = static_cast<double>(x - xL) / static_cast<double>(xR - xL);
                    writeVal(y, x, readVal(y, xL) * (1.0 - t) + readVal(y, xR) * t);
                    continue;
                }
                if (xL >= 0) { writeVal(y, x, readVal(y, xL)); continue; }
                if (xR < src.cols) { writeVal(y, x, readVal(y, xR)); continue; }
            }

            // Valid-neighbor median (expands radius up to 4 if cluster is larger)
            neigh.clear();
            for (int r = radius; r <= 4 && neigh.empty(); ++r) {
                const int y0 = std::max(0, y - r);
                const int y1 = std::min(src.rows - 1, y + r);
                const int x0 = std::max(0, x - r);
                const int x1 = std::min(src.cols - 1, x + r);
                for (int ny = y0; ny <= y1; ++ny) {
                    const auto *nmRow = defectMask8U.ptr<std::uint8_t>(ny);
                    for (int nx = x0; nx <= x1; ++nx) {
                        if (nmRow[nx] == 0) neigh.push_back(readVal(ny, nx));
                    }
                }
            }
            if (!neigh.empty()) {
                const std::size_t mid = neigh.size() / 2;
                std::nth_element(neigh.begin(), neigh.begin() + static_cast<std::ptrdiff_t>(mid), neigh.end());
                writeVal(y, x, neigh[mid]);
            }
        }
    }
    return out;
}

cv::Mat applyCalibrationPipeline(const cv::Mat &src,
                                 const CalibrationMapSet &maps,
                                 const LiveCalibrationOptions &opts) {
    if (src.empty()) return {};
    cv::Mat cur = src;
    if (opts.enableFlat && maps.hasFlat() && maps.gainMap32F.size() == src.size()) {
        const cv::Mat dark = (opts.enableDark && maps.hasDark() && maps.darkMap32F.size() == src.size())
                                 ? maps.darkMap32F
                                 : cv::Mat();
        cur = applyFlatCorrection(cur, dark, maps.gainMap32F);
    } else if (opts.enableDark && maps.hasDark() && maps.darkMap32F.size() == src.size()) {
        cur = applyDarkCorrection(cur, maps.darkMap32F);
    }
    if (opts.enableDefect && maps.hasDefectMap() && maps.defectMask8U.size() == cur.size()) {
        cur = applyDefectCorrection(cur, maps.defectMask8U, opts.defectRepairMode);
    }
    return cur;
}

bool saveDefectMaskFile(const cv::Mat &mask8U, const QString &path, QString *error) {
    if (mask8U.empty() || mask8U.type() != CV_8UC1) {
        if (error) *error = QStringLiteral("坏点掩膜为空或格式不是 8-bit 灰度");
        return false;
    }
    const QImage img = cvMatToQImageCopy(mask8U);
    QImageWriter writer(path, "png");
    if (!writer.write(img)) {
        if (error) *error = QStringLiteral("保存坏点掩膜失败：%1").arg(writer.errorString());
        return false;
    }
    return true;
}

bool loadDefectMaskFile(const QString &path, cv::Mat *outMask8U, QString *error) {
    if (!outMask8U) return false;
    cv::Mat m = loadGrayMatFromPath(path, error);
    if (m.empty()) return false;
    cv::Mat m8;
    if (m.depth() == CV_16U) {
        m.convertTo(m8, CV_8U, 1.0 / 257.0);
    } else {
        m8 = m;
    }
    cv::threshold(m8, *outMask8U, 0, 255, cv::THRESH_BINARY);
    return true;
}

// ============================================================================
// Registered Algorithms: Dark / Flat / Defect / Scatter
// ============================================================================

namespace {

class DarkCorrectionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("calib.dark"); }
    QString displayName() const override { return QStringLiteral("暗场校正"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("校准与平均"); }
    QString iconName() const override { return QStringLiteral("brightness_low"); }
    bool exposeInGenericRibbon() const override { return false; }
    QString description() const override {
        return QStringLiteral("减去暗场本底偏移（优先使用指定暗场文件，留空则使用当前校准工作区暗场）。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("darkPath"), QStringLiteral("暗场参考图路径"),
             QStringLiteral("留空时自动使用「平暗场与坏点校准」工作区已加载的暗场"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return calibError(*this, QStringLiteral("输入图像为空"));
        cv::Mat dark32;
        const QString path = params.value(QStringLiteral("darkPath")).toString().trimmed();
        if (!path.isEmpty()) {
            QString err;
            cv::Mat m = loadGrayMatFromPath(path, &err);
            if (m.empty()) return calibError(*this, QStringLiteral("暗场文件读取失败：%1").arg(err));
            if (m.size() != input.size()) {
                return calibError(*this, QStringLiteral("暗场尺寸 (%1×%2) 与目标图像 (%3×%4) 不一致")
                                             .arg(m.cols).arg(m.rows).arg(input.cols).arg(input.rows));
            }
            m.convertTo(dark32, CV_32F);
        } else {
            const auto maps = CalibrationWorkspace::instance().maps();
            if (!maps.hasDark() || maps.darkMap32F.size() != input.size()) {
                return calibError(*this, QStringLiteral("未配置同尺寸暗场参考图，请先在「平暗场与坏点校准」窗口加载或生成暗场"));
            }
            dark32 = maps.darkMap32F;
        }
        ctx.reportProgress(40);
        cv::Mat dst = applyDarkCorrection(input, dark32);
        ctx.reportProgress(100);
        return finalizeCalibResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

class FlatCorrectionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("calib.flat"); }
    QString displayName() const override { return QStringLiteral("平场校正"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("校准与平均"); }
    QString iconName() const override { return QStringLiteral("brightness_high"); }
    bool exposeInGenericRibbon() const override { return false; }
    QString description() const override {
        return QStringLiteral("增益归一化平场校正：(I - D) / (F - D) × 目标均值，消除探测器像元响应不均与渐晕。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("flatPath"), QStringLiteral("平场参考图路径"),
             QStringLiteral("留空时使用校准工作区已加载平场"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}},
            {QStringLiteral("darkPath"), QStringLiteral("暗场参考图路径（可选）"),
             QStringLiteral("配合平场同时减除暗场本底"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}},
            {QStringLiteral("targetMean"), QStringLiteral("目标均值（0=自动）"),
             QStringLiteral("设为 0 时自动保持平场中值动态范围"),
             ParameterKind::Double, 0.0, 0.0, 65535.0, 100.0, 1, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return calibError(*this, QStringLiteral("输入图像为空"));
        const double targetMean = params.value(QStringLiteral("targetMean"), 0.0).toDouble();
        const QString flatPath = params.value(QStringLiteral("flatPath")).toString().trimmed();
        const QString darkPath = params.value(QStringLiteral("darkPath")).toString().trimmed();

        CalibrationMapSet local;
        if (!flatPath.isEmpty()) {
            QString err;
            cv::Mat fm = loadGrayMatFromPath(flatPath, &err);
            if (fm.empty()) return calibError(*this, QStringLiteral("平场文件读取失败：%1").arg(err));
            if (fm.size() != input.size()) {
                return calibError(*this, QStringLiteral("平场尺寸与目标图像不一致"));
            }
            fm.convertTo(local.flatMap32F, CV_32F);
            if (!darkPath.isEmpty()) {
                cv::Mat dm = loadGrayMatFromPath(darkPath, &err);
                if (!dm.empty() && dm.size() == input.size()) dm.convertTo(local.darkMap32F, CV_32F);
            }
            local.rebuildGainMap(targetMean);
        } else {
            local = CalibrationWorkspace::instance().maps();
            if (!local.hasFlat() || local.gainMap32F.size() != input.size()) {
                return calibError(*this, QStringLiteral("未配置同尺寸平场参考图，请先在「平暗场与坏点校准」窗口加载或生成平场"));
            }
            if (targetMean > 1.0) local.rebuildGainMap(targetMean);
        }
        ctx.reportProgress(40);
        cv::Mat dst = applyFlatCorrection(input, local.darkMap32F, local.gainMap32F);
        ctx.reportProgress(100);
        return finalizeCalibResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

class DefectCorrectionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("calib.defect"); }
    QString displayName() const override { return QStringLiteral("坏点校正"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("校准与平均"); }
    QString iconName() const override { return QStringLiteral("border_all"); }
    bool exposeInGenericRibbon() const override { return false; }
    QString description() const override {
        return QStringLiteral("基于坏点图（BPM）或自动异常检测修复坏点、热点、死点及坏行/坏列。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("autoDetect"), QStringLiteral("未提供坏点图时自动检测"),
             QStringLiteral("使用局部 5×5 中值残差自动识别脉冲坏点/坏线"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("sigma"), QStringLiteral("自动检测 σ 阈值"),
             QStringLiteral("偏离局部中值超过 k·σ 视为坏点"),
             ParameterKind::Double, 6.0, 2.5, 20.0, 0.5, 1, QStringLiteral("σ"), {}, {}},
            {QStringLiteral("repairMode"), QStringLiteral("修复插值模式"),
             QStringLiteral("坏线感知模式对整行/整列采用垂直方向线性插值"),
             ParameterKind::Enum, QStringLiteral("line_aware"), 0, 2, 1, 0, {},
             {QStringLiteral("坏线感知 + 邻域中值（推荐）"), QStringLiteral("3×3 有效邻域中值"),
              QStringLiteral("5×5 有效邻域中值")},
             {QStringLiteral("line_aware"), QStringLiteral("median3"), QStringLiteral("median5")}},
            {QStringLiteral("maskPath"), QStringLiteral("坏点图掩膜路径（可选）"),
             QStringLiteral("留空时优先使用校准工作区坏点图，否则自动检测"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return calibError(*this, QStringLiteral("输入图像为空"));
        const QString maskPath = params.value(QStringLiteral("maskPath")).toString().trimmed();
        const bool autoDetect = params.value(QStringLiteral("autoDetect"), true).toBool();
        const double sigma = std::clamp(params.value(QStringLiteral("sigma"), 6.0).toDouble(), 2.5, 20.0);
        const QString modeStr = params.value(QStringLiteral("repairMode"), QStringLiteral("line_aware")).toString();

        DefectRepairMode rmode = DefectRepairMode::DirectionalLineAware;
        if (modeStr == QStringLiteral("median3")) rmode = DefectRepairMode::NeighborMedian3x3;
        else if (modeStr == QStringLiteral("median5")) rmode = DefectRepairMode::NeighborMedian5x5;

        cv::Mat mask;
        if (!maskPath.isEmpty()) {
            QString err;
            if (!loadDefectMaskFile(maskPath, &mask, &err) || mask.size() != input.size()) {
                return calibError(*this, QStringLiteral("加载同尺寸坏点掩膜失败：%1").arg(err));
            }
        } else {
            const auto maps = CalibrationWorkspace::instance().maps();
            if (maps.hasDefectMap() && maps.defectMask8U.size() == input.size()) {
                mask = maps.defectMask8U;
            } else if (autoDetect) {
                DefectDetectOptions dopt;
                dopt.localResidualSigma = sigma;
                mask = detectDefectMap({}, {}, input, dopt);
            } else {
                return calibError(*this, QStringLiteral("未提供坏点掩膜且未启用自动检测"));
            }
        }
        ctx.reportProgress(50);
        const int nDefects = cv::countNonZero(mask);
        cv::Mat dst = applyDefectCorrection(input, mask, rmode);
        ctx.reportProgress(100);
        return finalizeCalibResult(
            *this, input, std::move(dst), t0, ctx.skipQImageCopy,
            QStringLiteral("坏点校正（修复 %1 像素）· %2 ms").arg(nDefects).arg(elapsedMsSince(t0), 0, 'f', 1));
    }
};

// ============================================================================
// 散射校正 (Industrial X-Ray Kernel-based Scatter Estimation & Subtraction)
// ============================================================================
class ScatterCorrectionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("calib.scatter"); }
    QString displayName() const override { return QStringLiteral("散射校正"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("校准与平均"); }
    QString iconName() const override { return QStringLiteral("scan_dash"); }
    QString description() const override {
        return QStringLiteral("工业 X 射线卷积核散射校正：使用单/双高斯宽核估计低频散射雾翳并扣减，提升厚壁工件内部对比度。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("scatterFraction"), QStringLiteral("散射比例系数 α"),
             QStringLiteral("估计散射场占透射强度的扣减权重（0.02~0.65）"),
             ParameterKind::Double, 0.22, 0.02, 0.65, 0.02, 2, {}, {}, {}},
            {QStringLiteral("sigmaPx"), QStringLiteral("主散射核半径 σ1"),
             QStringLiteral("广角散射高斯核标准差（像素，典型 20~120 px）"),
             ParameterKind::Double, 45.0, 5.0, 200.0, 5.0, 1, QStringLiteral("px"), {}, {}},
            {QStringLiteral("dualKernel"), QStringLiteral("启用双高斯散射核"),
             QStringLiteral("叠加宽核（长程散射）与中核（近程前向散射）"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("autoDarkBaseline"), QStringLiteral("暗区基底自适应钳位"),
             QStringLiteral("按图像 1% 低分位自动约束最大散射扣减量，防止厚区出现负值截断"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("restoreRange"), QStringLiteral("补偿扣减后平均亮度"),
             QStringLiteral("按 1/(1-α) 补偿全局穿透增益，保持主信号动态范围"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return calibError(*this, QStringLiteral("输入图像为空"));
        double alpha = std::clamp(params.value(QStringLiteral("scatterFraction"), 0.22).toDouble(), 0.01, 0.75);
        const double sigma1 = std::clamp(params.value(QStringLiteral("sigmaPx"), 45.0).toDouble(), 5.0, 250.0);
        const bool dualKernel = params.value(QStringLiteral("dualKernel"), true).toBool();
        const bool autoDark = params.value(QStringLiteral("autoDarkBaseline"), true).toBool();
        const bool restoreRange = params.value(QStringLiteral("restoreRange"), true).toBool();

        const double maxVal = dynamicRangeMax(input);
        cv::Mat f32;
        input.convertTo(f32, CV_32F);
        ctx.reportProgress(20);

        // Compute fast downsampled wide-kernel Gaussian convolution for scatter field S(x,y)
        auto fastWideGaussian = [&](const cv::Mat &in, double sigma) -> cv::Mat {
            const int scale = (sigma >= 40.0 && std::min(in.cols, in.rows) >= 256) ? 4
                              : ((sigma >= 18.0 && std::min(in.cols, in.rows) >= 128) ? 2 : 1);
            if (scale == 1) {
                cv::Mat b;
                cv::GaussianBlur(in, b, cv::Size(0, 0), sigma, sigma, cv::BORDER_REFLECT_101);
                return b;
            }
            cv::Mat small, blurred, up;
            cv::resize(in, small, cv::Size(std::max(8, in.cols / scale), std::max(8, in.rows / scale)),
                       0, 0, cv::INTER_AREA);
            const double sSmall = std::max(1.0, sigma / static_cast<double>(scale));
            cv::GaussianBlur(small, blurred, cv::Size(0, 0), sSmall, sSmall, cv::BORDER_REFLECT_101);
            cv::resize(blurred, up, in.size(), 0, 0, cv::INTER_LINEAR);
            return up;
        };

        cv::Mat scatter = fastWideGaussian(f32, sigma1);
        if (dualKernel) {
            cv::Mat nearScatter = fastWideGaussian(f32, std::max(3.0, sigma1 * 0.28));
            scatter = 0.70f * scatter + 0.30f * nearScatter;
        }
        ctx.reportProgress(65);

        cv::Mat scatterScaled = static_cast<float>(alpha) * scatter;
        if (autoDark) {
            // Prevent scatter subtraction from exceeding 85% of local intensity (physical positivity constraint)
            cv::Mat cap = 0.85f * f32;
            cv::min(scatterScaled, cap, scatterScaled);
        }
        cv::Mat corrected = f32 - scatterScaled;
        if (restoreRange && alpha < 0.85) {
            corrected *= static_cast<float>(1.0 / (1.0 - alpha * 0.75));
        }
        cv::threshold(corrected, corrected, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(corrected, corrected, maxVal, maxVal, cv::THRESH_TRUNC);

        cv::Mat dst;
        corrected.convertTo(dst, input.depth());
        ctx.reportProgress(100);
        return finalizeCalibResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

} // namespace

void registerBuiltinCalibrationAlgorithms(ImageFilterRegistry &registry) {
    registry.registerAlgorithm(std::make_shared<DarkCorrectionAlgo>());
    registry.registerAlgorithm(std::make_shared<FlatCorrectionAlgo>());
    registry.registerAlgorithm(std::make_shared<DefectCorrectionAlgo>());
    registry.registerAlgorithm(std::make_shared<ScatterCorrectionAlgo>());
}

} // namespace ct::proc
