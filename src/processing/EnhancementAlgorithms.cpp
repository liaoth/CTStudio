#include "processing/ImageFilterFramework.h"
#include "processing/CvQtBridge.h"
#include "io/CtImageCodec.h"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

namespace ct::proc {
namespace {

using Clock = std::chrono::steady_clock;

double elapsedMsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

FilterExecutionResult finalizeResult(const IImageFilterAlgorithm &algo,
                                     const cv::Mat &input,
                                     cv::Mat output,
                                     Clock::time_point t0,
                                     bool skipQImageCopy = false,
                                     const QString &extra = {}) {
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
    res.summary = extra.isEmpty()
                      ? QStringLiteral("%1 · %2 ms").arg(algo.displayName()).arg(res.elapsedMs, 0, 'f', 1)
                      : extra;
    return res;
}

FilterExecutionResult errorResult(const IImageFilterAlgorithm &algo,
                                  const QString &msg) {
    FilterExecutionResult res;
    res.ok = false;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.errorMessage = msg;
    return res;
}

cv::Mat blendWithOriginal(const cv::Mat &orig, const cv::Mat &proc, double blend) {
    if (blend >= 0.999) return proc;
    if (blend <= 0.001) return orig.clone();
    cv::Mat out;
    cv::addWeighted(proc, blend, orig, 1.0 - blend, 0.0, out, orig.depth());
    return out;
}

// ============================================================================
// 1. 直方图均衡化 (Global Histogram Equalization - exact 65536-bin 16-bit CDF)
// ============================================================================
class HistEqualizeAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.hist_eq"); }
    QString displayName() const override { return QStringLiteral("直方图均衡化"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("data_histogram"); }
    QString description() const override {
        return QStringLiteral("全局直方图均衡化：8-bit 使用 OpenCV equalizeHist，16-bit 采用 65536 级无损精确 CDF 映射。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("blend"), QStringLiteral("混合强度"),
             QStringLiteral("与原图的混合比例（0.0 = 原图，1.0 = 完全均衡化）"),
             ParameterKind::Double, 1.0, 0.05, 1.0, 0.05, 2, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double blend = std::clamp(params.value(QStringLiteral("blend"), 1.0).toDouble(), 0.05, 1.0);
        ctx.reportProgress(25);

        cv::Mat eq;
        if (input.depth() == CV_8U) {
            cv::equalizeHist(input, eq);
        } else if (input.depth() == CV_32F) {
            // P1-19: Float32 histogram equalization via finite-range 65536-bin CDF preserving float range
            double mn = 0.0, mx = 0.0;
            bool hasFinite = false;
            for (int y = 0; y < input.rows; ++y) {
                const float *row = input.ptr<float>(y);
                for (int x = 0; x < input.cols; ++x) {
                    if (!std::isfinite(row[x])) continue;
                    const double v = static_cast<double>(row[x]);
                    if (!hasFinite) { mn = mx = v; hasFinite = true; }
                    else { mn = std::min(mn, v); mx = std::max(mx, v); }
                }
            }
            const double span = mx - mn;
            if (!hasFinite || span <= 1e-12 || !std::isfinite(span)) {
                eq = input.clone();
                cv::patchNaNs(eq, 0.0);
            } else {
                std::vector<std::uint64_t> hist(65536, 0);
                std::uint64_t total = 0;
                const double scale = 65535.0 / span;
                for (int y = 0; y < input.rows; ++y) {
                    const float *row = input.ptr<float>(y);
                    for (int x = 0; x < input.cols; ++x) {
                        if (!std::isfinite(row[x])) continue;
                        const int idx = std::clamp(static_cast<int>(std::lround((row[x] - mn) * scale)), 0, 65535);
                        ++hist[static_cast<std::size_t>(idx)];
                        ++total;
                    }
                }
                ctx.reportProgress(60);
                std::vector<float> lut(65536, static_cast<float>(mn));
                std::uint64_t cdf = 0, cdfMin = 0;
                bool foundMin = false;
                for (std::size_t i = 0; i < 65536; ++i) {
                    if (hist[i] > 0) {
                        cdf += hist[i];
                        if (!foundMin) { cdfMin = cdf; foundMin = true; }
                        const std::uint64_t denom = (total > cdfMin) ? (total - cdfMin) : 1ULL;
                        const double norm = static_cast<double>(cdf - cdfMin) / static_cast<double>(denom);
                        lut[i] = static_cast<float>(mn + norm * span);
                    }
                }
                eq.create(input.size(), CV_32FC1);
                for (int y = 0; y < input.rows; ++y) {
                    const float *srcRow = input.ptr<float>(y);
                    float *dstRow = eq.ptr<float>(y);
                    for (int x = 0; x < input.cols; ++x) {
                        if (!std::isfinite(srcRow[x])) { dstRow[x] = static_cast<float>(mn); continue; }
                        const int idx = std::clamp(static_cast<int>(std::lround((srcRow[x] - mn) * scale)), 0, 65535);
                        dstRow[x] = lut[static_cast<std::size_t>(idx)];
                    }
                }
            }
        } else {
            // Exact 65536-bin 16-bit histogram & CDF without 8-bit downsampling
            std::vector<std::uint64_t> hist(65536, 0);
            const std::uint64_t total = static_cast<std::uint64_t>(input.rows) *
                                        static_cast<std::uint64_t>(input.cols);
            for (int y = 0; y < input.rows; ++y) {
                const auto *row = input.ptr<std::uint16_t>(y);
                for (int x = 0; x < input.cols; ++x) ++hist[row[x]];
            }
            ctx.reportProgress(60);
            std::vector<std::uint16_t> lut(65536, 0);
            std::uint64_t cdf = 0;
            std::uint64_t cdfMin = 0;
            bool foundMin = false;
            for (std::size_t i = 0; i < 65536; ++i) {
                if (hist[i] > 0) {
                    cdf += hist[i];
                    if (!foundMin) {
                        cdfMin = cdf;
                        foundMin = true;
                    }
                    const std::uint64_t denom = (total > cdfMin) ? (total - cdfMin) : 1ULL;
                    const double mapped = static_cast<double>(cdf - cdfMin) * 65535.0 / static_cast<double>(denom);
                    lut[i] = static_cast<std::uint16_t>(std::clamp(std::lround(mapped), 0L, 65535L));
                }
            }
            eq.create(input.size(), CV_16UC1);
            for (int y = 0; y < input.rows; ++y) {
                const auto *srcRow = input.ptr<std::uint16_t>(y);
                auto *dstRow = eq.ptr<std::uint16_t>(y);
                for (int x = 0; x < input.cols; ++x) dstRow[x] = lut[srcRow[x]];
            }
        }
        cv::Mat dst = blendWithOriginal(input, eq, blend);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 2. CLAHE (Contrast Limited Adaptive Histogram Equalization - native 8U & 16U)
// ============================================================================
class ClaheAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.clahe"); }
    QString displayName() const override { return QStringLiteral("CLAHE 增强"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("image_sparkle"); }
    QString description() const override {
        return QStringLiteral("限制对比度自适应直方图均衡化（OpenCV CLAHE），原生支持 8/16-bit 局部细节增强。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("clipLimit"), QStringLiteral("对比度限制"),
             QStringLiteral("裁剪阈值（越大局部对比越强，过大会放大噪声）"),
             ParameterKind::Double, 2.5, 0.5, 40.0, 0.5, 2, {}, {}, {}},
            {QStringLiteral("tileGrid"), QStringLiteral("分块网格"),
             QStringLiteral("图像划分为 N×N 局部区域执行自适应均衡"),
             ParameterKind::Int, 8, 2, 32, 1, 0, QStringLiteral("格"), {}, {}},
            {QStringLiteral("blend"), QStringLiteral("混合强度"),
             QStringLiteral("与原图混合比例"),
             ParameterKind::Double, 1.0, 0.05, 1.0, 0.05, 2, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double clip = std::clamp(params.value(QStringLiteral("clipLimit"), 2.5).toDouble(), 0.5, 40.0);
        const int grid = std::clamp(params.value(QStringLiteral("tileGrid"), 8).toInt(), 2, 32);
        const double blend = std::clamp(params.value(QStringLiteral("blend"), 1.0).toDouble(), 0.05, 1.0);
        ctx.reportProgress(30);
        auto clahe = cv::createCLAHE(clip, cv::Size(grid, grid));
        cv::Mat eq;
        if (input.depth() == CV_32F) {
            cv::Mat clean = input.clone();
            cv::patchNaNs(clean, 0.0);
            double mn = 0.0, mx = 0.0;
            cv::minMaxLoc(clean, &mn, &mx);
            const double span = mx - mn;
            if (span > 1e-12 && std::isfinite(span)) {
                cv::Mat u16, eq16;
                clean.convertTo(u16, CV_16U, 65535.0 / span, -mn * 65535.0 / span);
                clahe->apply(u16, eq16);
                eq16.convertTo(eq, CV_32F, span / 65535.0, mn);
            } else {
                eq = std::move(clean);
            }
        } else {
            clahe->apply(input, eq);
        }
        cv::Mat dst = blendWithOriginal(input, eq, blend);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 3. 像素级灰度反转 (Pixel Invert - for recipes & pixel export)
// ============================================================================
class PixelInvertAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.invert"); }
    QString displayName() const override { return QStringLiteral("像素灰度反转"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("显示与直方图"); }
    QString iconName() const override { return QStringLiteral("color"); }
    bool exposeInGenericRibbon() const override { return false; } // Exposed via dedicated Display group action + recipes
    QString description() const override {
        return QStringLiteral("对 8/16-bit 源像素执行满量程反相（Max - I），可编入多步处理配方并支持撤销。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override { return {}; }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        ctx.reportProgress(40);
        cv::Mat dst;
        if (input.depth() == CV_16U) {
            cv::subtract(cv::Scalar(65535), input, dst);
        } else if (input.depth() == CV_32F) {
            cv::Mat clean = input.clone();
            cv::patchNaNs(clean, 0.0);
            const double maxV = dynamicRangeMax(clean);
            cv::subtract(cv::Scalar(maxV), clean, dst);
            cv::max(dst, 0.0f, dst);
            cv::min(dst, static_cast<float>(maxV), dst);
        } else {
            cv::bitwise_not(input, dst);
        }
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 4. USM 锐化 (Unsharp Mask - CV_32F lossless with noise-floor threshold)
// ============================================================================
class UsmSharpenAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.usm"); }
    QString displayName() const override { return QStringLiteral("USM 锐化"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("sparkle"); }
    QString description() const override {
        return QStringLiteral("非锐化掩膜（Unsharp Mask）：高频边缘增强 + 噪声死区阈值抑制平坦区噪点放大。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("sigma"), QStringLiteral("模糊半径 σ"),
             QStringLiteral("高斯低通核标准差，决定边缘增强宽度"),
             ParameterKind::Double, 1.5, 0.3, 15.0, 0.2, 2, QStringLiteral("px"), {}, {}},
            {QStringLiteral("amount"), QStringLiteral("锐化强度"),
             QStringLiteral("高频细节叠加倍率（0.1~5.0）"),
             ParameterKind::Double, 1.2, 0.1, 5.0, 0.1, 2, QStringLiteral("×"), {}, {}},
            {QStringLiteral("thresholdNorm"), QStringLiteral("噪声死区阈值"),
             QStringLiteral("相对动态范围的最小边缘幅值，低于此值不锐化"),
             ParameterKind::Double, 0.01, 0.0, 0.20, 0.005, 3, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double sigma = std::clamp(params.value(QStringLiteral("sigma"), 1.5).toDouble(), 0.3, 15.0);
        const double amount = std::clamp(params.value(QStringLiteral("amount"), 1.2).toDouble(), 0.1, 5.0);
        const double thresh = std::clamp(params.value(QStringLiteral("thresholdNorm"), 0.01).toDouble(), 0.0, 0.20);
        ctx.reportProgress(25);

        const double maxVal = dynamicRangeMax(input);
        cv::Mat f32, blurred, detail;
        input.convertTo(f32, CV_32F, 1.0 / maxVal);
        cv::GaussianBlur(f32, blurred, cv::Size(0, 0), sigma, sigma, cv::BORDER_REFLECT_101);
        detail = f32 - blurred;

        if (thresh > 1e-6) {
            cv::Mat absD = cv::abs(detail);
            cv::Mat mask;
            cv::compare(absD, thresh, mask, cv::CMP_GE);
            cv::Mat maskF;
            mask.convertTo(maskF, CV_32F, 1.0 / 255.0);
            detail = detail.mul(maskF);
        }
        cv::Mat out32 = f32 + static_cast<float>(amount) * detail;
        cv::threshold(out32, out32, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(out32, out32, 1.0, 1.0, cv::THRESH_TRUNC);
        cv::Mat dst;
        out32.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 5. 多频带增强 (Multi-Band / Multi-Scale Laplacian Pyramid Enhancement)
// ============================================================================
class MultiBandEnhanceAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.multiband"); }
    QString displayName() const override { return QStringLiteral("多频带增强"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("data_area"); }
    QString description() const override {
        return QStringLiteral("工业 X 射线拉普拉斯金字塔多尺度增强（类 MUSICA）：动态范围压缩与高中低频细节独立增益。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("levels"), QStringLiteral("频带层数"),
             QStringLiteral("多尺度拉普拉斯分解级数（3~6）"),
             ParameterKind::Int, 5, 3, 6, 1, 0, QStringLiteral("层"), {}, {}},
            {QStringLiteral("coarseGain"), QStringLiteral("粗尺度动态压缩"),
             QStringLiteral("<1.0 压缩厚薄大跨度动态范围，>1.0 增大全局对比"),
             ParameterKind::Double, 0.80, 0.25, 2.0, 0.05, 2, QStringLiteral("×"), {}, {}},
            {QStringLiteral("midGain"), QStringLiteral("中频结构增益"),
             QStringLiteral("增强气孔/夹杂/结构轮廓等中尺度对比"),
             ParameterKind::Double, 1.35, 0.20, 4.0, 0.1, 2, QStringLiteral("×"), {}, {}},
            {QStringLiteral("fineGain"), QStringLiteral("高频细节增益"),
             QStringLiteral("增强微裂纹与细小边缘细节"),
             ParameterKind::Double, 1.50, 0.20, 4.0, 0.1, 2, QStringLiteral("×"), {}, {}},
            {QStringLiteral("noiseFloorNorm"), QStringLiteral("高频噪底门限"),
             QStringLiteral("细尺度中低于此幅度的随机噪声不放大（防止背景起噪）"),
             ParameterKind::Double, 0.008, 0.0, 0.10, 0.002, 3, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int maxLvl = std::max(2, static_cast<int>(std::floor(std::log2(std::min(input.rows, input.cols)))) - 2);
        const int levels = std::clamp(params.value(QStringLiteral("levels"), 5).toInt(), 2, std::min(6, maxLvl));
        const double coarseGain = std::clamp(params.value(QStringLiteral("coarseGain"), 0.80).toDouble(), 0.2, 2.5);
        const double midGain = std::clamp(params.value(QStringLiteral("midGain"), 1.35).toDouble(), 0.2, 4.0);
        const double fineGain = std::clamp(params.value(QStringLiteral("fineGain"), 1.50).toDouble(), 0.2, 4.0);
        const double noiseFloor = std::clamp(params.value(QStringLiteral("noiseFloorNorm"), 0.008).toDouble(), 0.0, 0.15);

        const double maxVal = dynamicRangeMax(input);
        cv::Mat cur;
        input.convertTo(cur, CV_32F, 1.0 / maxVal);

        // Build Gaussian & Laplacian pyramids
        std::vector<cv::Mat> lapBands;
        lapBands.reserve(static_cast<std::size_t>(levels));
        for (int l = 0; l < levels; ++l) {
            if (ctx.isCanceled()) {
                FilterExecutionResult c;
                c.canceled = true;
                c.algorithmId = id();
                c.algorithmName = displayName();
                return c;
            }
            cv::Mat down, up;
            cv::pyrDown(cur, down);
            cv::pyrUp(down, up, cur.size());
            lapBands.push_back(cur - up);
            cur = down;
            ctx.reportProgress(10 + ((l + 1) * 40) / levels);
        }

        // Compress / adjust coarse residual around its mean to preserve average brightness
        const double baseMean = cv::mean(cur)[0];
        cur = static_cast<float>(baseMean) + static_cast<float>(coarseGain) * (cur - static_cast<float>(baseMean));

        // Reconstruct bottom-up with frequency-dependent gain + soft noise gate on finest levels
        for (int l = levels - 1; l >= 0; --l) {
            if (ctx.isCanceled()) {
                FilterExecutionResult c;
                c.canceled = true;
                c.algorithmId = id();
                c.algorithmName = displayName();
                return c;
            }
            const double t = (levels > 1) ? (static_cast<double>(l) / static_cast<double>(levels - 1)) : 0.0;
            // l = 0 is finest detail, l = levels-1 is coarsest detail
            const float gain = static_cast<float>(fineGain * (1.0 - t) + midGain * t);
            cv::Mat band = lapBands[static_cast<std::size_t>(l)];

            if (l <= 1 && noiseFloor > 1e-6) {
                // Smooth soft-attenuation weight for tiny noise fluctuations in finest bands
                const float nf = static_cast<float>(noiseFloor * (l == 0 ? 1.0 : 0.5));
                cv::Mat absB = cv::abs(band);
                cv::Mat w;
                cv::divide(absB, absB + nf, w);
                cv::Mat effGain = 1.0f + (gain - 1.0f) * w;
                band = band.mul(effGain);
            } else {
                band *= gain;
            }

            cv::Mat up;
            cv::pyrUp(cur, up, band.size());
            cur = up + band;
            ctx.reportProgress(50 + ((levels - l) * 45) / levels);
        }

        cv::threshold(cur, cur, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(cur, cur, 1.0, 1.0, cv::THRESH_TRUNC);
        cv::Mat dst;
        cur.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 6. 同态滤波 (Homomorphic Filtering - Log + DFT High-Frequency Emphasis + Exp)
// ============================================================================
class HomomorphicFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.homomorphic"); }
    QString displayName() const override { return QStringLiteral("同态滤波"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("brightness_low"); }
    QString description() const override {
        return QStringLiteral("对数频域同态滤波：抑制射线照射不均匀低频分量，同时增强高频透射细节对比度。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("gammaLow"), QStringLiteral("低频增益 γL"),
             QStringLiteral("<1.0 抑制照度不均匀背景"),
             ParameterKind::Double, 0.65, 0.10, 1.20, 0.05, 2, {}, {}, {}},
            {QStringLiteral("gammaHigh"), QStringLiteral("高频增益 γH"),
             QStringLiteral(">1.0 增强局部边缘与结构细节"),
             ParameterKind::Double, 1.60, 1.00, 4.00, 0.05, 2, {}, {}, {}},
            {QStringLiteral("cutoffNorm"), QStringLiteral("截止频率 D0（归一化）"),
             QStringLiteral("相对图像对角频域半径的高通截止频率"),
             ParameterKind::Double, 0.08, 0.01, 0.50, 0.01, 3, {}, {}, {}},
            {QStringLiteral("sharpness"), QStringLiteral("过渡坡度 c"),
             QStringLiteral("滤波器从低频到高频过渡的陡峭系数"),
             ParameterKind::Double, 1.0, 0.2, 5.0, 0.2, 2, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double gL = std::clamp(params.value(QStringLiteral("gammaLow"), 0.65).toDouble(), 0.05, 1.5);
        const double gH = std::clamp(params.value(QStringLiteral("gammaHigh"), 1.60).toDouble(), 1.0, 5.0);
        const double d0Norm = std::clamp(params.value(QStringLiteral("cutoffNorm"), 0.08).toDouble(), 0.005, 0.5);
        const double c = std::clamp(params.value(QStringLiteral("sharpness"), 1.0).toDouble(), 0.1, 10.0);

        const double maxVal = dynamicRangeMax(input);
        cv::Mat f64;
        input.convertTo(f64, CV_64F, 1.0 / maxVal);
        sanitizeNonFinite(f64, 0.0);
        cv::max(f64, 0.0, f64); // Guard against negative Float32 inputs before log
        cv::Mat logImg;
        cv::log(f64 + 1e-3, logImg);

        const int optH = cv::getOptimalDFTSize(logImg.rows);
        const int optW = cv::getOptimalDFTSize(logImg.cols);
        cv::Mat padded;
        cv::copyMakeBorder(logImg, padded, 0, optH - logImg.rows, 0, optW - logImg.cols, cv::BORDER_REFLECT_101);
        ctx.reportProgress(25);

        cv::Mat planes[] = {padded, cv::Mat::zeros(padded.size(), CV_64F)};
        cv::Mat complexI;
        cv::merge(planes, 2, complexI);
        cv::dft(complexI, complexI);
        cv::split(complexI, planes);

        const double d0 = std::max(1.0, d0Norm * std::hypot(static_cast<double>(optW) * 0.5,
                                                            static_cast<double>(optH) * 0.5));
        const double invD02 = 1.0 / (d0 * d0);
        for (int y = 0; y < optH; ++y) {
            if (ctx.isCanceled()) {
                FilterExecutionResult c;
                c.canceled = true;
                c.algorithmId = id();
                c.algorithmName = displayName();
                return c;
            }
            const double dy = (y <= optH / 2) ? static_cast<double>(y) : static_cast<double>(y - optH);
            auto *reRow = planes[0].ptr<double>(y);
            auto *imRow = planes[1].ptr<double>(y);
            for (int x = 0; x < optW; ++x) {
                const double dx = (x <= optW / 2) ? static_cast<double>(x) : static_cast<double>(x - optW);
                const double d2 = dx * dx + dy * dy;
                const double H = (gH - gL) * (1.0 - std::exp(-c * d2 * invD02)) + gL;
                reRow[x] *= H;
                imRow[x] *= H;
            }
        }
        ctx.reportProgress(65);

        cv::merge(planes, 2, complexI);
        cv::idft(complexI, complexI, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT);
        cv::Mat filteredLog = complexI(cv::Rect(0, 0, input.cols, input.rows)).clone();

        cv::Mat expImg;
        cv::exp(filteredLog, expImg);
        expImg -= 1e-3;

        // Preserve input mean & scale safely into [0, 1] without harsh clipping
        double minV = 0.0, maxV = 0.0;
        cv::minMaxLoc(expImg, &minV, &maxV);
        if (maxV - minV > 1e-9) {
            expImg = (expImg - minV) / (maxV - minV);
        } else {
            expImg.setTo(0.5);
        }
        cv::Mat dst;
        expImg.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 7. 背景减除 (Background Subtraction: Morph Open / Large Gaussian / 2D Poly Fit / Ref Image)
// ============================================================================
class BackgroundSubtractAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("enhance.bg_subtract"); }
    QString displayName() const override { return QStringLiteral("背景减除"); }
    QString ribbonPage() const override { return QStringLiteral("图像增强与校准"); }
    QString ribbonGroup() const override { return QStringLiteral("对比与锐化"); }
    QString iconName() const override { return QStringLiteral("image_shadow"); }
    QString description() const override {
        return QStringLiteral("工业射线背景不均校正：支持形态学滚动球/开运算、大核高斯、2D 多项式曲面拟合（修阳极效应）及参考背景图扣除。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("mode"), QStringLiteral("背景估计方式"),
             QStringLiteral("选择背景模型或外部参考背景图"),
             ParameterKind::Enum, QStringLiteral("poly2"), 0, 3, 1, 0, {},
             {QStringLiteral("2D 二次多项式曲面拟合"), QStringLiteral("大核高斯低通估计"),
              QStringLiteral("形态学开运算/滚动球近似"), QStringLiteral("外部参考背景图扣除")},
             {QStringLiteral("poly2"), QStringLiteral("gaussian"),
              QStringLiteral("morph_open"), QStringLiteral("ref_image")}},
            {QStringLiteral("radius"), QStringLiteral("背景尺度半径"),
             QStringLiteral("高斯/形态学模式的核半径（像素）"),
             ParameterKind::Int, 31, 5, 151, 2, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("polyOrder"), QStringLiteral("多项式阶数"),
             QStringLiteral("仅多项式拟合模式有效（1=平面, 2=二次曲面, 3=三次曲面）"),
             ParameterKind::Int, 2, 1, 3, 1, 0, QStringLiteral("阶"), {}, {}},
            {QStringLiteral("strength"), QStringLiteral("扣除强度"),
             QStringLiteral("背景扣除权重（0.2~1.0）"),
             ParameterKind::Double, 1.0, 0.2, 1.0, 0.05, 2, {}, {}, {}},
            {QStringLiteral("preserveMean"), QStringLiteral("保持平均灰度偏移"),
             QStringLiteral("减去背景趋势后加回背景均值，防止整体变黑"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("refPath"), QStringLiteral("参考背景图路径"),
             QStringLiteral("仅“外部参考背景图扣除”模式生效"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const QString mode = params.value(QStringLiteral("mode"), QStringLiteral("poly2")).toString();
        const int radius = std::clamp(params.value(QStringLiteral("radius"), 31).toInt(), 5, 151);
        const int polyOrder = std::clamp(params.value(QStringLiteral("polyOrder"), 2).toInt(), 1, 3);
        const double strength = std::clamp(params.value(QStringLiteral("strength"), 1.0).toDouble(), 0.1, 1.0);
        const bool preserveMean = params.value(QStringLiteral("preserveMean"), true).toBool();

        const double maxVal = dynamicRangeMax(input);
        cv::Mat f32, bg32;
        input.convertTo(f32, CV_32F);
        ctx.reportProgress(20);

        if (mode == QStringLiteral("ref_image")) {
            const QString refPath = params.value(QStringLiteral("refPath")).toString().trimmed();
            if (refPath.isEmpty()) {
                return errorResult(*this, QStringLiteral("请选择参考背景图像文件"));
            }
            io::LoadedCtImage loaded;
            QString err;
            if (!io::loadCtImageFile(refPath, &loaded, &err) || loaded.image.isNull()) {
                return errorResult(*this, QStringLiteral("读取参考背景图失败：%1").arg(err));
            }
            cv::Mat refMat = qImageToCvMatCopy(loaded.image);
            if (refMat.size() != input.size()) {
                cv::resize(refMat, refMat, input.size(), 0, 0, cv::INTER_LINEAR);
            }
            refMat.convertTo(bg32, CV_32F);
        } else if (mode == QStringLiteral("gaussian")) {
            const double sigma = std::max(3.0, static_cast<double>(radius));
            cv::GaussianBlur(f32, bg32, cv::Size(0, 0), sigma, sigma, cv::BORDER_REFLECT_101);
        } else if (mode == QStringLiteral("morph_open")) {
            const int k = std::max(3, (radius * 2) | 1);
            // Downsample for very large kernels to maintain interactive speed
            const int scale = (k > 41) ? 4 : (k > 21 ? 2 : 1);
            cv::Mat work = f32;
            if (scale > 1) {
                cv::resize(f32, work, cv::Size(std::max(8, f32.cols / scale), std::max(8, f32.rows / scale)),
                           0, 0, cv::INTER_AREA);
            }
            const int ks = std::max(3, ((k / scale) | 1));
            cv::Mat se = cv::getStructuringElement(cv::MORPH_ELLIPSE, cv::Size(ks, ks));
            cv::Mat opened;
            cv::morphologyEx(work, opened, cv::MORPH_OPEN, se);
            if (scale > 1) {
                cv::resize(opened, bg32, f32.size(), 0, 0, cv::INTER_LINEAR);
            } else {
                bg32 = std::move(opened);
            }
        } else {
            // 2D polynomial surface fitting via SVD least squares over subsampled grid
            const int nTerms = (polyOrder + 1) * (polyOrder + 2) / 2;
            const int stepY = std::max(1, f32.rows / 64);
            const int stepX = std::max(1, f32.cols / 64);
            std::vector<double> aRows;
            std::vector<double> bVals;
            for (int y = 0; y < f32.rows; y += stepY) {
                const double ny = (2.0 * y / std::max(1, f32.rows - 1)) - 1.0;
                const float *row = f32.ptr<float>(y);
                for (int x = 0; x < f32.cols; x += stepX) {
                    const double nx = (2.0 * x / std::max(1, f32.cols - 1)) - 1.0;
                    for (int deg = 0; deg <= polyOrder; ++deg) {
                        for (int px = 0; px <= deg; ++px) {
                            const int py = deg - px;
                            aRows.push_back(std::pow(nx, px) * std::pow(ny, py));
                        }
                    }
                    bVals.push_back(static_cast<double>(row[x]));
                }
            }
            const int nSamples = static_cast<int>(bVals.size());
            if (nSamples < nTerms) {
                bg32 = cv::Mat(f32.size(), CV_32F, cv::Scalar(cv::mean(f32)[0]));
            } else {
                cv::Mat A(nSamples, nTerms, CV_64F, aRows.data());
                cv::Mat B(nSamples, 1, CV_64F, bVals.data());
                cv::Mat coeffs;
                if (!cv::solve(A, B, coeffs, cv::DECOMP_SVD) || coeffs.rows < nTerms) {
                    bg32 = cv::Mat(f32.size(), CV_32F, cv::Scalar(cv::mean(f32)[0]));
                } else {
                    bg32.create(f32.size(), CV_32F);
                    for (int y = 0; y < f32.rows; ++y) {
                        if (ctx.isCanceled()) {
                            FilterExecutionResult c;
                            c.canceled = true;
                            c.algorithmId = id();
                            c.algorithmName = displayName();
                            return c;
                        }
                        const double ny = (2.0 * y / std::max(1, f32.rows - 1)) - 1.0;
                        float *outRow = bg32.ptr<float>(y);
                        for (int x = 0; x < f32.cols; ++x) {
                            const double nx = (2.0 * x / std::max(1, f32.cols - 1)) - 1.0;
                            double val = 0.0;
                            int idx = 0;
                            for (int deg = 0; deg <= polyOrder; ++deg) {
                                for (int px = 0; px <= deg; ++px) {
                                    const int py = deg - px;
                                    val += coeffs.at<double>(idx++, 0) * std::pow(nx, px) * std::pow(ny, py);
                                }
                            }
                            outRow[x] = static_cast<float>(val);
                        }
                    }
                }
            }
        }
        ctx.reportProgress(75);

        const float offset = preserveMean ? static_cast<float>(cv::mean(bg32)[0]) : 0.0f;
        cv::Mat out32 = f32 - static_cast<float>(strength) * (bg32 - offset);
        cv::threshold(out32, out32, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(out32, out32, maxVal, maxVal, cv::THRESH_TRUNC);
        cv::Mat dst;
        out32.convertTo(dst, input.depth());
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 8. 形态学处理 (Morphological Operations - native 8U & 16U)
// ============================================================================
class MorphologyAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("morph.ops"); }
    QString displayName() const override { return QStringLiteral("形态学处理"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("频域与形态学"); }
    QString iconName() const override { return QStringLiteral("shapes"); }
    QString description() const override {
        return QStringLiteral("原生 8/16-bit 数学形态学：腐蚀、膨胀、开运算、闭运算、形态学梯度、顶帽（亮缺陷）与黑帽（暗气孔/裂纹）。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("op"), QStringLiteral("形态学运算"),
             QStringLiteral("顶帽突出暗底亮目标，黑帽突出亮底暗气孔/裂纹"),
             ParameterKind::Enum, QStringLiteral("open"), 0, 6, 1, 0, {},
             {QStringLiteral("腐蚀 (Erode)"), QStringLiteral("膨胀 (Dilate)"),
              QStringLiteral("开运算 (Open)"), QStringLiteral("闭运算 (Close)"),
              QStringLiteral("形态学梯度 (Gradient)"), QStringLiteral("白顶帽 (Top-Hat)"),
              QStringLiteral("黑帽 (Black-Hat)")},
             {QStringLiteral("erode"), QStringLiteral("dilate"),
              QStringLiteral("open"), QStringLiteral("close"),
              QStringLiteral("gradient"), QStringLiteral("tophat"),
              QStringLiteral("blackhat")}},
            {QStringLiteral("shape"), QStringLiteral("结构元形状"),
             QStringLiteral("形态学结构元素几何形状"),
             ParameterKind::Enum, QStringLiteral("ellipse"), 0, 2, 1, 0, {},
             {QStringLiteral("椭圆 (Ellipse)"), QStringLiteral("矩形 (Rect)"), QStringLiteral("十字 (Cross)")},
             {QStringLiteral("ellipse"), QStringLiteral("rect"), QStringLiteral("cross")}},
            {QStringLiteral("kernelSize"), QStringLiteral("结构元尺寸"),
             QStringLiteral("奇数核宽度（3~61 px）"),
             ParameterKind::Int, 5, 3, 61, 2, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("iterations"), QStringLiteral("迭代次数"),
             QStringLiteral("连续执行次数"),
             ParameterKind::Int, 1, 1, 10, 1, 0, QStringLiteral("次"), {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const QString opStr = params.value(QStringLiteral("op"), QStringLiteral("open")).toString();
        const QString shapeStr = params.value(QStringLiteral("shape"), QStringLiteral("ellipse")).toString();
        int k = std::clamp(params.value(QStringLiteral("kernelSize"), 5).toInt(), 3, 61);
        if ((k & 1) == 0) ++k;
        const int iters = std::clamp(params.value(QStringLiteral("iterations"), 1).toInt(), 1, 10);

        int morphShape = cv::MORPH_ELLIPSE;
        if (shapeStr == QStringLiteral("rect")) morphShape = cv::MORPH_RECT;
        else if (shapeStr == QStringLiteral("cross")) morphShape = cv::MORPH_CROSS;

        int morphOp = cv::MORPH_OPEN;
        if (opStr == QStringLiteral("erode")) morphOp = cv::MORPH_ERODE;
        else if (opStr == QStringLiteral("dilate")) morphOp = cv::MORPH_DILATE;
        else if (opStr == QStringLiteral("close")) morphOp = cv::MORPH_CLOSE;
        else if (opStr == QStringLiteral("gradient")) morphOp = cv::MORPH_GRADIENT;
        else if (opStr == QStringLiteral("tophat")) morphOp = cv::MORPH_TOPHAT;
        else if (opStr == QStringLiteral("blackhat")) morphOp = cv::MORPH_BLACKHAT;

        ctx.reportProgress(30);
        cv::Mat se = cv::getStructuringElement(morphShape, cv::Size(k, k));
        cv::Mat dst;
        cv::morphologyEx(input, dst, morphOp, se, cv::Point(-1, -1), iters, cv::BORDER_REFLECT_101);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

} // namespace

void registerBuiltinEnhancementAlgorithms(ImageFilterRegistry &registry) {
    registry.registerAlgorithm(std::make_shared<HistEqualizeAlgo>());
    registry.registerAlgorithm(std::make_shared<ClaheAlgo>());
    registry.registerAlgorithm(std::make_shared<PixelInvertAlgo>());
    registry.registerAlgorithm(std::make_shared<UsmSharpenAlgo>());
    registry.registerAlgorithm(std::make_shared<MultiBandEnhanceAlgo>());
    registry.registerAlgorithm(std::make_shared<HomomorphicFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<BackgroundSubtractAlgo>());
    registry.registerAlgorithm(std::make_shared<MorphologyAlgo>());
}

} // namespace ct::proc
