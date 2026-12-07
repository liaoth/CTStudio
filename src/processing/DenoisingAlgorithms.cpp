#include "ImageFilterFramework.h"
#include "CvQtBridge.h"

#include <opencv2/imgproc.hpp>
#include <opencv2/photo.hpp>
#include <opencv2/ximgproc.hpp>
#include <opencv2/xphoto.hpp>

extern "C" {
#include <wavelib.h>
}

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <numeric>
#include <thread>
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
                      ? QStringLiteral("%1 · %2 ms · σ: %3 → %4")
                            .arg(algo.displayName())
                            .arg(res.elapsedMs, 0, 'f', 1)
                            .arg(res.sigmaBefore, 0, 'f', 1)
                            .arg(res.sigmaAfter, 0, 'f', 1)
                      : extra;
    return res;
}

FilterExecutionResult canceledResult(const IImageFilterAlgorithm &algo,
                                     Clock::time_point t0) {
    FilterExecutionResult res;
    res.ok = false;
    res.canceled = true;
    res.algorithmId = algo.id();
    res.algorithmName = algo.displayName();
    res.elapsedMs = elapsedMsSince(t0);
    res.errorMessage = QStringLiteral("操作已取消");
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

// ============================================================================
// 1. 均值滤波 (Mean Filter - cv::blur)
// ============================================================================
class MeanFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.mean"); }
    QString displayName() const override { return QStringLiteral("均值滤波"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV cv::blur 盒式均值平滑，原生支持 8/16-bit。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {{QStringLiteral("radius"), QStringLiteral("滤波半径"),
                 QStringLiteral("窗口尺寸为 2r+1（如 r=2 对应 5×5）"),
                 ParameterKind::Int, 2, 1, 15, 1, 0, QStringLiteral("px"), {}, {}}};
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int r = std::clamp(params.value(QStringLiteral("radius"), 2).toInt(), 1, 15);
        const int ksize = 2 * r + 1;
        ctx.reportProgress(30);
        cv::Mat dst;
        cv::blur(input, dst, cv::Size(ksize, ksize), cv::Point(-1, -1),
                 cv::BORDER_REFLECT_101);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 2. 高斯滤波 (Gaussian Filter - cv::GaussianBlur)
// ============================================================================
class GaussianFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.gaussian"); }
    QString displayName() const override { return QStringLiteral("高斯滤波"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV cv::GaussianBlur 可分离高斯卷积，抑制高斯白噪声。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {{QStringLiteral("sigma"), QStringLiteral("空间标准差 σ"),
                 QStringLiteral("高斯核标准差，越大越平滑"),
                 ParameterKind::Double, 1.5, 0.3, 15.0, 0.2, 2, QStringLiteral("px"), {}, {}}};
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double sigma =
            std::clamp(params.value(QStringLiteral("sigma"), 1.5).toDouble(), 0.3, 15.0);
        ctx.reportProgress(30);
        cv::Mat dst;
        cv::GaussianBlur(input, dst, cv::Size(0, 0), sigma, sigma, cv::BORDER_REFLECT_101);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 3. 中值滤波 (Median Filter - cv::medianBlur + 16-bit large-kernel lossless)
// ============================================================================
class MedianFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.median"); }
    QString displayName() const override { return QStringLiteral("中值滤波"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV cv::medianBlur 去除坏点/脉冲/椒盐噪声，16-bit 大核保持无损精度。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {{QStringLiteral("radius"), QStringLiteral("窗口半径"),
                 QStringLiteral("窗口尺寸为 2r+1（r=1→3×3, r=2→5×5）"),
                 ParameterKind::Int, 1, 1, 7, 1, 0, QStringLiteral("px"), {}, {}}};
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int r = std::clamp(params.value(QStringLiteral("radius"), 1).toInt(), 1, 7);
        const int ksize = 2 * r + 1;
        ctx.reportProgress(20);
        cv::Mat dst;
        if (input.depth() == CV_8U || ksize <= 5) {
            cv::Mat cleanIn = input;
            if (input.depth() == CV_32F) {
                cleanIn = input.clone();
                cv::patchNaNs(cleanIn, 0.0);
            }
            cv::medianBlur(cleanIn, dst, ksize);
            ctx.reportProgress(100);
            return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
        }
        // OpenCV cv::medianBlur restricts CV_16U and CV_32F to ksize <= 5; preserve full native
        // precision for ksize >= 7 with controlled cv::parallel_for_ stripes and cancel checks.
        cv::Mat padded;
        cv::copyMakeBorder(input, padded, r, r, r, r, cv::BORDER_REFLECT_101);
        const bool isFloat = (input.depth() == CV_32F);
        if (isFloat) {
            cv::patchNaNs(padded, 0.0);
        }
        dst.create(input.size(), isFloat ? CV_32FC1 : CV_16UC1);
        const int winArea = ksize * ksize;
        const int mid = winArea / 2;
        const int numStripes = std::max(1, std::min(input.rows, cv::getNumThreads() * 2));
        const int rowsPerStripe = (input.rows + numStripes - 1) / numStripes;
        std::atomic<int> doneRows{0};

        cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
            std::vector<std::uint16_t> buf16(isFloat ? 0 : static_cast<std::size_t>(winArea));
            std::vector<float> bufF(isFloat ? static_cast<std::size_t>(winArea) : 0);
            for (int s = range.start; s < range.end; ++s) {
                const int y0 = s * rowsPerStripe;
                const int y1 = std::min(input.rows, y0 + rowsPerStripe);
                for (int y = y0; y < y1; ++y) {
                    if (ctx.isCanceled()) return;
                    if (isFloat) {
                        auto *outRow = dst.ptr<float>(y);
                        for (int x = 0; x < input.cols; ++x) {
                            std::size_t idx = 0;
                            for (int dy = 0; dy < ksize; ++dy) {
                                const auto *pRow = padded.ptr<float>(y + dy) + x;
                                for (int dx = 0; dx < ksize; ++dx) {
                                    bufF[idx++] = pRow[dx];
                                }
                            }
                            std::nth_element(bufF.begin(), bufF.begin() + mid, bufF.end());
                            outRow[x] = bufF[static_cast<std::size_t>(mid)];
                        }
                    } else {
                        auto *outRow = dst.ptr<std::uint16_t>(y);
                        for (int x = 0; x < input.cols; ++x) {
                            std::size_t idx = 0;
                            for (int dy = 0; dy < ksize; ++dy) {
                                const auto *pRow = padded.ptr<std::uint16_t>(y + dy) + x;
                                for (int dx = 0; dx < ksize; ++dx) {
                                    buf16[idx++] = pRow[dx];
                                }
                            }
                            std::nth_element(buf16.begin(), buf16.begin() + mid, buf16.end());
                            outRow[x] = buf16[static_cast<std::size_t>(mid)];
                        }
                    }
                    const int done = ++doneRows;
                    if ((done & 31) == 0) {
                        ctx.reportProgress(20 + (done * 75) / std::max(1, input.rows));
                    }
                }
            }
        });
        if (ctx.isCanceled()) return canceledResult(*this, t0);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 4. 双边滤波 (Bilateral Filter - cv::bilateralFilter in lossless CV_32F)
// ============================================================================
class BilateralFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.bilateral"); }
    QString displayName() const override { return QStringLiteral("双边滤波"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("photo_filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV cv::bilateralFilter 空间+值域保边平滑，16-bit 经 CV_32F 无损处理。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("diameter"), QStringLiteral("邻域直径"),
             QStringLiteral("像素邻域直径（0 表示由空间 σ 自动推导）"),
             ParameterKind::Int, 9, 3, 25, 2, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("sigmaSpace"), QStringLiteral("空间 σ"),
             QStringLiteral("空间高斯权重标准差"),
             ParameterKind::Double, 3.0, 0.5, 20.0, 0.5, 1, QStringLiteral("px"), {}, {}},
            {QStringLiteral("sigmaColorNorm"), QStringLiteral("值域 σ（归一化）"),
             QStringLiteral("相对满量程灰度值域保边阈值（0.01~0.50）"),
             ParameterKind::Double, 0.08, 0.005, 0.50, 0.01, 3, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int d = std::clamp(params.value(QStringLiteral("diameter"), 9).toInt(), 3, 25);
        const double sSpace =
            std::clamp(params.value(QStringLiteral("sigmaSpace"), 3.0).toDouble(), 0.5, 20.0);
        const double sColorNorm =
            std::clamp(params.value(QStringLiteral("sigmaColorNorm"), 0.08).toDouble(),
                       0.005, 0.50);
        ctx.reportProgress(25);
        const double maxVal = dynamicRangeMax(input);
        cv::Mat f32, dst32, dst;
        input.convertTo(f32, CV_32F, 1.0 / maxVal);
        cv::bilateralFilter(f32, dst32, d, sColorNorm, sSpace, cv::BORDER_REFLECT_101);
        dst32.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 5. 导向滤波 (Guided Filter - cv::ximgproc::guidedFilter)
// ============================================================================
class GuidedFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.guided"); }
    QString displayName() const override { return QStringLiteral("导向滤波"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("photo_filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV contrib cv::ximgproc::guidedFilter O(N) 无梯度反转保边滤波。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("radius"), QStringLiteral("窗口半径"),
             QStringLiteral("局部线性模型半径"),
             ParameterKind::Int, 4, 1, 20, 1, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("eps"), QStringLiteral("正则化系数 ε"),
             QStringLiteral("归一化灰度方差正则项（越大越平滑，越小越保边）"),
             ParameterKind::Double, 0.004, 0.0001, 0.20, 0.001, 4, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int radius =
            std::clamp(params.value(QStringLiteral("radius"), 4).toInt(), 1, 20);
        const double eps =
            std::clamp(params.value(QStringLiteral("eps"), 0.004).toDouble(),
                       1e-5, 0.25);
        ctx.reportProgress(25);
        const double maxVal = dynamicRangeMax(input);
        cv::Mat f32, dst32, dst;
        input.convertTo(f32, CV_32F, 1.0 / maxVal);
        cv::ximgproc::guidedFilter(f32, f32, dst32, radius, eps);
        dst32.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 6. 非局部均值 (Non-Local Means - cv::fastNlMeansDenoising native 8U & 16U)
// ============================================================================
class NonLocalMeansAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.nlm"); }
    QString displayName() const override { return QStringLiteral("非局部均值"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("photo_filter"); }
    QString description() const override {
        return QStringLiteral("OpenCV photo cv::fastNlMeansDenoising（原生支持 CV_16U 与 CV_8U）。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("hNorm"), QStringLiteral("滤波强度 h（归一化）"),
             QStringLiteral("相对动态范围的噪声抑制强度（0.005~0.20）"),
             ParameterKind::Double, 0.04, 0.005, 0.20, 0.005, 3, {}, {}, {}},
            {QStringLiteral("templateWindow"), QStringLiteral("相似块尺寸"),
             QStringLiteral("奇数，推荐 5 或 7"),
             ParameterKind::Int, 7, 3, 11, 2, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("searchWindow"), QStringLiteral("搜索窗尺寸"),
             QStringLiteral("奇数，越大效果越好但越耗时"),
             ParameterKind::Int, 15, 7, 31, 2, 0, QStringLiteral("px"), {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double hNorm =
            std::clamp(params.value(QStringLiteral("hNorm"), 0.04).toDouble(), 0.005, 0.25);
        int tmpl = std::clamp(params.value(QStringLiteral("templateWindow"), 7).toInt(), 3, 11);
        int srch = std::clamp(params.value(QStringLiteral("searchWindow"), 15).toInt(), 7, 31);
        if ((tmpl & 1) == 0) ++tmpl;
        if ((srch & 1) == 0) ++srch;
        if (srch < tmpl) srch = tmpl + 2;

        ctx.reportProgress(20);
        cv::Mat dst;
        if (input.depth() == CV_32F) {
            // P1-19: fastNlMeansDenoising only accepts 8U/16U -> map finite Float32 via 16U cleanly
            cv::Mat clean = input.clone();
            cv::patchNaNs(clean, 0.0);
            double mn = 0.0, mx = 0.0;
            cv::minMaxLoc(clean, &mn, &mx);
            const double span = mx - mn;
            if (span > 1e-12 && std::isfinite(span)) {
                cv::Mat u16, out16;
                clean.convertTo(u16, CV_16U, 65535.0 / span, -mn * 65535.0 / span);
                const float h16 = static_cast<float>(std::max(1.0, hNorm * 65535.0));
                cv::fastNlMeansDenoising(u16, out16, std::vector<float>{h16}, tmpl, srch, cv::NORM_L1);
                out16.convertTo(dst, CV_32F, span / 65535.0, mn);
            } else {
                dst = std::move(clean);
            }
        } else {
            const double maxVal = dynamicRangeMax(input);
            const float h = static_cast<float>(std::max(1.0, hNorm * maxVal));
            const std::vector<float> hVec{h};
            // OpenCV fastNlMeansDenoising natively supports CV_16U with NORM_L1 and CV_8U with NORM_L2
            const int normType = (input.depth() == CV_16U) ? cv::NORM_L1 : cv::NORM_L2;
            cv::fastNlMeansDenoising(input, dst, hVec, tmpl, srch, normType);
        }
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 7. 各向异性扩散 (Perona-Malik: 8U -> cv::ximgproc::anisotropicDiffusion,
//    16U -> OpenCV CV_32F vectorized Perona-Malik preserving full 16-bit!)
// ============================================================================
class AnisotropicDiffusionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.anisotropic"); }
    QString displayName() const override { return QStringLiteral("各向异性扩散"); }
    QString ribbonGroup() const override { return QStringLiteral("基础与保边降噪"); }
    QString iconName() const override { return QStringLiteral("photo_filter"); }
    QString description() const override {
        return QStringLiteral("Perona-Malik 偏微分保边扩散（8-bit 调用 ximgproc::anisotropicDiffusion，16-bit 全浮点无损 OpenCV 矩阵迭代）。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("iterations"), QStringLiteral("迭代次数"),
             QStringLiteral("PDE 扩散步数"),
             ParameterKind::Int, 12, 1, 60, 1, 0, QStringLiteral("次"), {}, {}},
            {QStringLiteral("kappaNorm"), QStringLiteral("边缘敏感度 κ（归一化）"),
             QStringLiteral("梯度低于 κ 时平滑，高于 κ 时保持边缘"),
             ParameterKind::Double, 0.05, 0.005, 0.30, 0.005, 3, {}, {}, {}},
            {QStringLiteral("alpha"), QStringLiteral("时间步长 λ"),
             QStringLiteral("稳定扩散步长（≤ 0.25）"),
             ParameterKind::Double, 0.15, 0.02, 0.25, 0.01, 2, {}, {}, {}},
            {QStringLiteral("model"), QStringLiteral("传导函数"),
             QStringLiteral("PM1 指数型适合高对比边缘；PM2 倒数型适合宽大区域"),
             ParameterKind::Enum, QStringLiteral("pm1"), 0, 1, 1, 0, {},
             {QStringLiteral("PM1 指数型"), QStringLiteral("PM2 倒数型")},
             {QStringLiteral("pm1"), QStringLiteral("pm2")}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const int niters =
            std::clamp(params.value(QStringLiteral("iterations"), 12).toInt(), 1, 60);
        const double kappaNorm =
            std::clamp(params.value(QStringLiteral("kappaNorm"), 0.05).toDouble(), 0.005, 0.30);
        const double alpha =
            std::clamp(params.value(QStringLiteral("alpha"), 0.15).toDouble(), 0.02, 0.25);
        const QString model = params.value(QStringLiteral("model"), QStringLiteral("pm1")).toString();

        // 8-bit PM1 uses official opencv_contrib cv::ximgproc::anisotropicDiffusion!
        if (input.depth() == CV_8U && model == QStringLiteral("pm1")) {
            ctx.reportProgress(25);
            cv::Mat bgr, bgrOut, grayOut;
            cv::cvtColor(input, bgr, cv::COLOR_GRAY2BGR);
            const float K = static_cast<float>(std::max(1.0, kappaNorm * 255.0));
            cv::ximgproc::anisotropicDiffusion(bgr, bgrOut, static_cast<float>(alpha), K, niters);
            cv::cvtColor(bgrOut, grayOut, cv::COLOR_BGR2GRAY);
            ctx.reportProgress(100);
            return finalizeResult(*this, input, std::move(grayOut), t0, ctx.skipQImageCopy);
        }

        // 16-bit (or PM2): Full CV_32F OpenCV vectorized Perona-Malik PDE (zero 8-bit quantization!)
        const double maxVal = dynamicRangeMax(input);
        cv::Mat u;
        input.convertTo(u, CV_32F, 1.0 / maxVal);
        const float invK2 = static_cast<float>(1.0 / (kappaNorm * kappaNorm));
        const float step = static_cast<float>(alpha);

        static const cv::Mat kN = (cv::Mat_<float>(3, 3) << 0, 1, 0, 0, -1, 0, 0, 0, 0);
        static const cv::Mat kS = (cv::Mat_<float>(3, 3) << 0, 0, 0, 0, -1, 0, 0, 1, 0);
        static const cv::Mat kE = (cv::Mat_<float>(3, 3) << 0, 0, 0, 0, -1, 1, 0, 0, 0);
        static const cv::Mat kW = (cv::Mat_<float>(3, 3) << 0, 0, 0, 1, -1, 0, 0, 0, 0);

        auto conductance = [&](const cv::Mat &grad, cv::Mat &c) {
            cv::multiply(grad, grad, c);
            c *= invK2;
            if (model == QStringLiteral("pm1")) {
                cv::exp(-c, c);
            } else {
                c += 1.0f;
                cv::divide(1.0f, c, c);
            }
        };

        cv::Mat dN, dS, dE, dW, cN, cS, cE, cW;
        for (int it = 0; it < niters; ++it) {
            if (ctx.isCanceled()) return canceledResult(*this, t0);
            cv::filter2D(u, dN, CV_32F, kN, cv::Point(-1, -1), 0.0, cv::BORDER_REPLICATE);
            cv::filter2D(u, dS, CV_32F, kS, cv::Point(-1, -1), 0.0, cv::BORDER_REPLICATE);
            cv::filter2D(u, dE, CV_32F, kE, cv::Point(-1, -1), 0.0, cv::BORDER_REPLICATE);
            cv::filter2D(u, dW, CV_32F, kW, cv::Point(-1, -1), 0.0, cv::BORDER_REPLICATE);

            conductance(dN, cN);
            conductance(dS, cS);
            conductance(dE, cE);
            conductance(dW, cW);

            u += step * (cN.mul(dN) + cS.mul(dS) + cE.mul(dE) + cW.mul(dW));
            if ((it & 3) == 0) {
                ctx.reportProgress(10 + ((it + 1) * 85) / niters);
            }
        }
        cv::Mat dst;
        cv::threshold(u, u, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(u, u, 1.0, 1.0, cv::THRESH_TRUNC);
        u.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 8. 维纳滤波 (Adaptive Local Spatial Wiener + OpenCV DFT Frequency Wiener)
// ============================================================================
class WienerFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.wiener"); }
    QString displayName() const override { return QStringLiteral("维纳滤波"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("高级与时域降噪"); }
    QString iconName() const override { return QStringLiteral("wand"); }
    QString description() const override {
        return QStringLiteral("基于 OpenCV 的自适应局部统计维纳滤波（自动 MAD 噪声估测）与频域 DFT 维纳滤波。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("mode"), QStringLiteral("实现模式"),
             QStringLiteral("局部自适应空域维纳（推荐，无振铃）或频域 DFT 维纳"),
             ParameterKind::Enum, QStringLiteral("spatial"), 0, 1, 1, 0, {},
             {QStringLiteral("空域局部自适应"), QStringLiteral("频域 DFT 维纳")},
             {QStringLiteral("spatial"), QStringLiteral("frequency")}},
            {QStringLiteral("radius"), QStringLiteral("局部统计半径"),
             QStringLiteral("空域局部均值/方差计算窗口半径"),
             ParameterKind::Int, 2, 1, 10, 1, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("autoSigma"), QStringLiteral("自动估测噪声 σ"),
             QStringLiteral("使用 Immerkaer 拉普拉斯 MAD 自动估计噪声方差"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("noiseSigmaNorm"), QStringLiteral("手动噪声 σ（归一化）"),
             QStringLiteral("关闭自动估测时生效"),
             ParameterKind::Double, 0.03, 0.002, 0.25, 0.005, 3, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const QString mode =
            params.value(QStringLiteral("mode"), QStringLiteral("spatial")).toString();
        const int radius =
            std::clamp(params.value(QStringLiteral("radius"), 2).toInt(), 1, 10);
        const bool autoSigma = params.value(QStringLiteral("autoSigma"), true).toBool();
        const double maxVal = dynamicRangeMax(input);
        double sigmaNorm =
            std::clamp(params.value(QStringLiteral("noiseSigmaNorm"), 0.03).toDouble(),
                       0.001, 0.30);
        if (autoSigma) {
            sigmaNorm = std::max(1e-4, estimateNoiseSigma(input) / maxVal);
        }
        ctx.reportProgress(25);

        cv::Mat f64;
        input.convertTo(f64, CV_64F, 1.0 / maxVal);

        cv::Mat out64;
        if (mode == QStringLiteral("frequency")) {
            // Frequency-domain Wiener using OpenCV cv::dft / cv::idft
            const int optH = cv::getOptimalDFTSize(f64.rows);
            const int optW = cv::getOptimalDFTSize(f64.cols);
            cv::Mat padded;
            cv::copyMakeBorder(f64, padded, 0, optH - f64.rows, 0, optW - f64.cols,
                               cv::BORDER_REFLECT_101);
            cv::Mat planes[] = {padded, cv::Mat::zeros(padded.size(), CV_64F)};
            cv::Mat complexI;
            cv::merge(planes, 2, complexI);
            cv::dft(complexI, complexI);

            cv::split(complexI, planes);
            cv::Mat power;
            cv::magnitude(planes[0], planes[1], power);
            cv::multiply(power, power, power);

            const double noisePow =
                sigmaNorm * sigmaNorm * static_cast<double>(optH * optW);
            cv::Mat signalPow;
            cv::max(power - noisePow, 0.0, signalPow);
            cv::Mat gain;
            cv::divide(signalPow, power + 1e-12, gain);

            cv::multiply(planes[0], gain, planes[0]);
            cv::multiply(planes[1], gain, planes[1]);
            cv::merge(planes, 2, complexI);
            cv::idft(complexI, complexI, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT);
            out64 = complexI(cv::Rect(0, 0, f64.cols, f64.rows)).clone();
        } else {
            // Adaptive local spatial Wiener filter via OpenCV cv::boxFilter
            const int ksize = 2 * radius + 1;
            cv::Mat mean, meanSq;
            cv::boxFilter(f64, mean, CV_64F, cv::Size(ksize, ksize),
                          cv::Point(-1, -1), true, cv::BORDER_REFLECT_101);
            cv::boxFilter(f64.mul(f64), meanSq, CV_64F, cv::Size(ksize, ksize),
                          cv::Point(-1, -1), true, cv::BORDER_REFLECT_101);
            cv::Mat localVar;
            cv::max(meanSq - mean.mul(mean), 0.0, localVar);

            const double noiseVar = sigmaNorm * sigmaNorm;
            cv::Mat diff = f64 - mean;
            cv::Mat num, den, gain;
            cv::max(localVar - noiseVar, 0.0, num);
            cv::max(localVar, noiseVar + 1e-12, den);
            cv::divide(num, den, gain);
            out64 = mean + gain.mul(diff);
        }

        cv::threshold(out64, out64, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(out64, out64, 1.0, 1.0, cv::THRESH_TRUNC);
        cv::Mat dst;
        out64.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 9. 小波降噪 (2D Multi-Level DWT via GitHub rafat/wavelib, BSD-3-Clause)
// ============================================================================
class WaveletDenoiseAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.wavelet"); }
    QString displayName() const override { return QStringLiteral("小波降噪"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("高级与时域降噪"); }
    QString iconName() const override { return QStringLiteral("wand"); }
    QString description() const override {
        return QStringLiteral("基于 GitHub 开源库 rafat/wavelib（BSD-3-Clause）的 2D 多层小波变换 + BayesShrink/VisuShrink 阈值降噪。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("family"), QStringLiteral("小波基"),
             QStringLiteral("wavelib 支持的经典正交/双正交小波族"),
             ParameterKind::Enum, QStringLiteral("db4"), 0, 5, 1, 0, {},
             {QStringLiteral("Haar"), QStringLiteral("Daubechies db2"),
              QStringLiteral("Daubechies db4"), QStringLiteral("Symlet sym4"),
              QStringLiteral("Coiflet coif2"), QStringLiteral("Biorthogonal bior4.4")},
             {QStringLiteral("haar"), QStringLiteral("db2"),
              QStringLiteral("db4"), QStringLiteral("sym4"),
              QStringLiteral("coif2"), QStringLiteral("bior4.4")}},
            {QStringLiteral("levels"), QStringLiteral("分解层数"),
             QStringLiteral("2D DWT 多分辨率分解级数"),
             ParameterKind::Int, 3, 1, 4, 1, 0, QStringLiteral("级"), {}, {}},
            {QStringLiteral("thresholdMode"), QStringLiteral("阈值函数"),
             QStringLiteral("软阈值平滑连续，硬阈值更保留尖锐跳变"),
             ParameterKind::Enum, QStringLiteral("soft"), 0, 1, 1, 0, {},
             {QStringLiteral("软阈值 (Soft)"), QStringLiteral("硬阈值 (Hard)")},
             {QStringLiteral("soft"), QStringLiteral("hard")}},
            {QStringLiteral("thresholdScale"), QStringLiteral("阈值倍率"),
             QStringLiteral("乘以 BayesShrink/MAD 自适应阈值（默认 1.0）"),
             ParameterKind::Double, 1.0, 0.2, 3.0, 0.1, 2, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        if (input.rows < 8 || input.cols < 8) {
            return errorResult(*this, QStringLiteral("小波降噪要求图像尺寸至少为 8×8 像素"));
        }
        const QString fam =
            params.value(QStringLiteral("family"), QStringLiteral("db4")).toString();
        const int maxPossibleLevel =
            std::max(1, static_cast<int>(std::floor(
                            std::log2(static_cast<double>(std::min(input.rows, input.cols))))) - 2);
        const int levels = std::clamp(params.value(QStringLiteral("levels"), 3).toInt(),
                                      1, std::min(4, maxPossibleLevel));
        const bool soft =
            (params.value(QStringLiteral("thresholdMode"), QStringLiteral("soft")).toString() ==
             QStringLiteral("soft"));
        const double scale =
            std::clamp(params.value(QStringLiteral("thresholdScale"), 1.0).toDouble(),
                       0.1, 4.0);

        ctx.reportProgress(15);
        const int align = 1 << levels;
        const int padH = ((input.rows + align - 1) / align) * align;
        const int padW = ((input.cols + align - 1) / align) * align;
        const double maxVal = dynamicRangeMax(input);

        cv::Mat f64, padded;
        input.convertTo(f64, CV_64F, 1.0 / maxVal);
        sanitizeNonFinite(f64, 0.0);
        cv::copyMakeBorder(f64, padded, 0, padH - input.rows, 0, padW - input.cols,
                           cv::BORDER_REFLECT_101);

        std::vector<double> signal(static_cast<std::size_t>(padH) * static_cast<std::size_t>(padW));
        for (int y = 0; y < padH; ++y) {
            std::memcpy(signal.data() + static_cast<std::size_t>(y) * padW,
                        padded.ptr<double>(y),
                        static_cast<std::size_t>(padW) * sizeof(double));
        }

        // RAII guards for wavelib C handles (exception-safe, zero leaks on early exit)
        struct WaveGuard {
            wave_object obj = nullptr;
            wt2_object wt = nullptr;
            double *coeffs = nullptr;
            ~WaveGuard() {
                if (coeffs) free(coeffs);
                if (wt) wt2_free(wt);
                if (obj) wave_free(obj);
            }
        } wg;

        const QByteArray famBytes = fam.toLatin1();
        wg.obj = wave_init(famBytes.data());
        if (!wg.obj) {
            return errorResult(*this, QStringLiteral("wavelib 初始化小波基失败：%1").arg(fam));
        }
        wg.wt = wt2_init(wg.obj, "dwt", padH, padW, levels);
        if (!wg.wt) {
            return errorResult(*this, QStringLiteral("wavelib 创建 2D DWT 上下文失败"));
        }

        ctx.reportProgress(35);
        wg.coeffs = dwt2(wg.wt, signal.data());
        if (!wg.coeffs) {
            return errorResult(*this, QStringLiteral("wavelib dwt2 分解失败"));
        }

        // Estimate noise sigma from finest diagonal subband HH1 (level = 1, "D") via MAD!
        int hhRows = 0, hhCols = 0;
        double *hh1 = getWT2Coeffs(wg.wt, wg.coeffs, 1, const_cast<char *>("D"), &hhRows, &hhCols);
        double sigmaN = 0.0;
        if (hh1 && hhRows > 0 && hhCols > 0) {
            const std::size_t n = static_cast<std::size_t>(hhRows) * static_cast<std::size_t>(hhCols);
            std::vector<double> absHh(n);
            for (std::size_t i = 0; i < n; ++i) absHh[i] = std::abs(hh1[i]);
            const std::size_t mid = n / 2;
            std::nth_element(absHh.begin(), absHh.begin() + static_cast<std::ptrdiff_t>(mid),
                             absHh.end());
            sigmaN = absHh[mid] / 0.67448975;
        }
        if (sigmaN <= 1e-9) {
            sigmaN = estimateNoiseSigma(input) / maxVal;
        }
        const double noiseVar = sigmaN * sigmaN;

        ctx.reportProgress(60);
        // Apply BayesShrink (per-subband adaptive) soft/hard thresholding to all detail bands!
        const char *detailBands[] = {"H", "V", "D"};
        for (int lev = 1; lev <= levels; ++lev) {
            if (ctx.isCanceled()) {
                return canceledResult(*this, t0);
            }
            for (const char *band : detailBands) {
                int br = 0, bc = 0;
                double *sub = getWT2Coeffs(wg.wt, wg.coeffs, lev, const_cast<char *>(band), &br, &bc);
                if (!sub || br <= 0 || bc <= 0) continue;
                const std::size_t n = static_cast<std::size_t>(br) * static_cast<std::size_t>(bc);
                double sumSq = 0.0;
                for (std::size_t i = 0; i < n; ++i) sumSq += sub[i] * sub[i];
                const double bandVar = sumSq / static_cast<double>(n);
                const double sigSigma = std::sqrt(std::max(0.0, bandVar - noiseVar));
                const double universalT =
                    sigmaN * std::sqrt(2.0 * std::log(static_cast<double>(std::max<std::size_t>(2, n))));
                const double thresh =
                    scale * (sigSigma > 1e-8 ? std::min(universalT, noiseVar / sigSigma) : universalT);
                for (std::size_t i = 0; i < n; ++i) {
                    const double v = sub[i];
                    const double av = std::abs(v);
                    if (av <= thresh) {
                        sub[i] = 0.0;
                    } else if (soft) {
                        sub[i] = (v > 0.0 ? 1.0 : -1.0) * (av - thresh);
                    }
                }
            }
        }

        ctx.reportProgress(80);
        std::vector<double> recon(signal.size(), 0.0);
        idwt2(wg.wt, wg.coeffs, recon.data());

        cv::Mat reconMat(padH, padW, CV_64F, recon.data());
        cv::Mat cropped = reconMat(cv::Rect(0, 0, input.cols, input.rows)).clone();
        cv::threshold(cropped, cropped, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(cropped, cropped, 1.0, 1.0, cv::THRESH_TRUNC);
        cv::Mat dst;
        cropped.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 10. BM3D (Official OpenCV contrib cv::xphoto::bm3dDenoising - native 8U & 16U!)
// ============================================================================
class Bm3dDenoiseAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.bm3d"); }
    QString displayName() const override { return QStringLiteral("BM3D 降噪"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("高级与时域降噪"); }
    QString iconName() const override { return QStringLiteral("wand"); }
    QString description() const override {
        return QStringLiteral("OpenCV contrib cv::xphoto::bm3dDenoising 两阶段三维块匹配协同滤波，原生支持 CV_16UC1 与 CV_8UC1。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("autoH"), QStringLiteral("自动估测强度 h"),
             QStringLiteral("按估计噪声 σ 自动按 8/16-bit 动态范围换算 BM3D 强度 h"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("hNorm"), QStringLiteral("手动强度 h（归一化）"),
             QStringLiteral("关闭自动估测时生效（0.005~0.20）"),
             ParameterKind::Double, 0.035, 0.005, 0.20, 0.005, 3, {}, {}, {}},
            {QStringLiteral("templateWindow"), QStringLiteral("块尺寸"),
             QStringLiteral("2 的幂次：4 或 8"),
             ParameterKind::Enum, QStringLiteral("4"), 0, 1, 1, 0, {},
             {QStringLiteral("4×4（快）"), QStringLiteral("8×8（高精度）")},
             {QStringLiteral("4"), QStringLiteral("8")}},
            {QStringLiteral("searchWindow"), QStringLiteral("搜索窗尺寸"),
             QStringLiteral("推荐 16"),
             ParameterKind::Int, 16, 8, 32, 4, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("slidingStep"), QStringLiteral("滑动步长"),
             QStringLiteral("步长 2 提速 4× 且精度接近步长 1"),
             ParameterKind::Int, 2, 1, 4, 1, 0, QStringLiteral("px"), {}, {}},
            {QStringLiteral("stepMode"), QStringLiteral("协同阶段"),
             QStringLiteral("全两步（硬阈值+协同维纳）质量最佳；仅第一步速度更快"),
             ParameterKind::Enum, QStringLiteral("all"), 0, 1, 1, 0, {},
             {QStringLiteral("两阶段完整 (STEPALL)"), QStringLiteral("快速一阶段 (STEP1)")},
             {QStringLiteral("all"), QStringLiteral("step1")}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const bool autoH = params.value(QStringLiteral("autoH"), true).toBool();
        const double maxVal = dynamicRangeMax(input);
        double hVal =
            std::clamp(params.value(QStringLiteral("hNorm"), 0.035).toDouble(), 0.002, 0.25) *
            maxVal;
        if (autoH) {
            const double est = estimateNoiseSigma(input);
            hVal = std::max(input.depth() == CV_16U ? 25.0 : 2.0, est * 1.15);
        }
        const int tmpl =
            (params.value(QStringLiteral("templateWindow"), QStringLiteral("4")).toString() ==
             QStringLiteral("8"))
                ? 8
                : 4;
        const int srch =
            std::clamp(params.value(QStringLiteral("searchWindow"), 16).toInt(), 8, 32);
        const int step =
            std::clamp(params.value(QStringLiteral("slidingStep"), 2).toInt(), 1, 4);
        const int bm3dStep =
            (params.value(QStringLiteral("stepMode"), QStringLiteral("all")).toString() ==
             QStringLiteral("step1"))
                ? cv::xphoto::BM3D_STEP1
                : cv::xphoto::BM3D_STEPALL;

        ctx.reportProgress(20);
        cv::Mat dst;
        if (input.depth() == CV_32F) {
            // P1-19: bm3dDenoising only accepts 8U/16U -> map finite Float32 via 16U cleanly
            cv::Mat clean = input.clone();
            cv::patchNaNs(clean, 0.0);
            double mn = 0.0, mx = 0.0;
            cv::minMaxLoc(clean, &mn, &mx);
            const double span = mx - mn;
            if (span > 1e-12 && std::isfinite(span)) {
                cv::Mat u16, out16;
                clean.convertTo(u16, CV_16U, 65535.0 / span, -mn * 65535.0 / span);
                const double h16 = autoH
                                       ? std::max(25.0, estimateNoiseSigma(u16) * 1.15)
                                       : (std::clamp(params.value(QStringLiteral("hNorm"), 0.035).toDouble(),
                                                     0.002, 0.25) * 65535.0);
                cv::xphoto::bm3dDenoising(
                    u16, out16, static_cast<float>(h16), tmpl, srch,
                    250000, 40000, 8, step, 2.0f, cv::NORM_L1,
                    bm3dStep, cv::xphoto::HAAR);
                out16.convertTo(dst, CV_32F, span / 65535.0, mn);
            } else {
                dst = std::move(clean);
            }
        } else {
            // OpenCV bm3dDenoising natively supports CV_16U with NORM_L1 and CV_8U with NORM_L2.
            const int normType = (input.depth() == CV_16U) ? cv::NORM_L1 : cv::NORM_L2;
            const int bmStep1 = (input.depth() == CV_16U) ? 250000 : 2500;
            const int bmStep2 = (input.depth() == CV_16U) ? 40000 : 400;
            cv::xphoto::bm3dDenoising(
                input, dst, static_cast<float>(hVal), tmpl, srch,
                bmStep1, bmStep2, 8, step, 2.0f, normType,
                bm3dStep, cv::xphoto::HAAR);
        }
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 11. 总变分降噪 (Total Variation: 8U -> cv::denoise_TVL1,
//     16U -> OpenCV CV_32F vectorized Chambolle-ROF dual projection!)
// ============================================================================
class TotalVariationDenoiseAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.tv"); }
    QString displayName() const override { return QStringLiteral("总变分降噪"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("高级与时域降噪"); }
    QString iconName() const override { return QStringLiteral("wand"); }
    QString description() const override {
        return QStringLiteral("总变分（TV / ROF）降噪：8-bit 调用 OpenCV cv::denoise_TVL1，16-bit 采用 OpenCV CV_32F Chambolle 对偶投影无损保边。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("weightNorm"), QStringLiteral("正则权重 λ"),
             QStringLiteral("越大平滑越强，越小越贴近原图"),
             ParameterKind::Double, 0.04, 0.005, 0.30, 0.005, 3, {}, {}, {}},
            {QStringLiteral("iterations"), QStringLiteral("迭代次数"),
             QStringLiteral("对偶投影迭代步数"),
             ParameterKind::Int, 30, 5, 100, 5, 0, QStringLiteral("次"), {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        const auto t0 = Clock::now();
        if (input.empty()) return errorResult(*this, QStringLiteral("输入图像为空"));
        const double weight =
            std::clamp(params.value(QStringLiteral("weightNorm"), 0.04).toDouble(),
                       0.005, 0.30);
        const int niters =
            std::clamp(params.value(QStringLiteral("iterations"), 30).toInt(), 5, 100);

        if (input.depth() == CV_8U) {
            ctx.reportProgress(25);
            // OpenCV denoise_TVL1 uses lambda inversely proportional to smoothing strength
            const double lambda = std::clamp(0.06 / std::max(0.005, weight), 0.15, 4.0);
            std::vector<cv::Mat> obs{input};
            cv::Mat dst;
            cv::denoise_TVL1(obs, dst, lambda, niters);
            ctx.reportProgress(100);
            return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
        }

        // 16-bit: Chambolle (2004) dual projection algorithm in OpenCV CV_32F!
        const double maxVal = dynamicRangeMax(input);
        cv::Mat f;
        input.convertTo(f, CV_32F, 1.0 / maxVal);
        cv::Mat px = cv::Mat::zeros(f.size(), CV_32F);
        cv::Mat py = cv::Mat::zeros(f.size(), CV_32F);
        const float lam = static_cast<float>(weight);
        const float tau = 0.125f;

        cv::Mat divP(f.size(), CV_32F), u(f.size(), CV_32F);
        cv::Mat ux(f.size(), CV_32F), uy(f.size(), CV_32F), normG(f.size(), CV_32F);

        for (int it = 0; it < niters; ++it) {
            if (ctx.isCanceled()) return canceledResult(*this, t0);
            // Backward divergence of p
            divP.setTo(0.0f);
            for (int y = 0; y < f.rows; ++y) {
                const float *pxRow = px.ptr<float>(y);
                const float *pyRow = py.ptr<float>(y);
                const float *pyPrev = (y > 0) ? py.ptr<float>(y - 1) : nullptr;
                float *dRow = divP.ptr<float>(y);
                for (int x = 0; x < f.cols; ++x) {
                    const float dx = (x < f.cols - 1 ? pxRow[x] : 0.0f) -
                                     (x > 0 ? pxRow[x - 1] : 0.0f);
                    const float dy = (y < f.rows - 1 ? pyRow[x] : 0.0f) -
                                     (pyPrev ? pyPrev[x] : 0.0f);
                    dRow[x] = dx + dy;
                }
            }
            u = f + lam * divP;

            // Forward gradient of u
            ux.setTo(0.0f);
            uy.setTo(0.0f);
            for (int y = 0; y < f.rows; ++y) {
                const float *uRow = u.ptr<float>(y);
                const float *uNext = (y + 1 < f.rows) ? u.ptr<float>(y + 1) : nullptr;
                float *uxRow = ux.ptr<float>(y);
                float *uyRow = uy.ptr<float>(y);
                for (int x = 0; x < f.cols; ++x) {
                    uxRow[x] = (x + 1 < f.cols) ? (uRow[x + 1] - uRow[x]) : 0.0f;
                    uyRow[x] = uNext ? (uNext[x] - uRow[x]) : 0.0f;
                }
            }

            cv::magnitude(ux, uy, normG);
            const float step = tau / lam;
            cv::Mat denom = 1.0f + step * normG;
            cv::divide(px + step * ux, denom, px);
            cv::divide(py + step * uy, denom, py);

            if ((it & 3) == 0) {
                ctx.reportProgress(10 + ((it + 1) * 85) / niters);
            }
        }

        // Final primal reconstruction u = f + lam * div(p)
        divP.setTo(0.0f);
        for (int y = 0; y < f.rows; ++y) {
            const float *pxRow = px.ptr<float>(y);
            const float *pyRow = py.ptr<float>(y);
            const float *pyPrev = (y > 0) ? py.ptr<float>(y - 1) : nullptr;
            float *dRow = divP.ptr<float>(y);
            for (int x = 0; x < f.cols; ++x) {
                const float dx = (x < f.cols - 1 ? pxRow[x] : 0.0f) -
                                 (x > 0 ? pxRow[x - 1] : 0.0f);
                const float dy = (y < f.rows - 1 ? pyRow[x] : 0.0f) -
                                 (pyPrev ? pyPrev[x] : 0.0f);
                dRow[x] = dx + dy;
            }
        }
        u = f + lam * divP;
        cv::threshold(u, u, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(u, u, 1.0, 1.0, cv::THRESH_TRUNC);
        cv::Mat dst;
        u.convertTo(dst, input.depth(), maxVal);
        ctx.reportProgress(100);
        return finalizeResult(*this, input, std::move(dst), t0, ctx.skipQImageCopy);
    }
};

// ============================================================================
// 12. 多帧递归滤波 (Temporal Recursive Filter - OpenCV accumulateWeighted)
// ============================================================================
class MultiFrameRecursiveAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("denoise.recursive"); }
    QString displayName() const override { return QStringLiteral("多帧递归滤波"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("高级与时域降噪"); }
    QString iconName() const override { return QStringLiteral("wand"); }
    bool isTemporalMultiFrame() const override { return true; }
    QString description() const override {
        return QStringLiteral("基于 OpenCV cv::accumulateWeighted 的时域多帧递归滤波（含运动自适应防拖影），支持实时采集流与离线多帧堆栈。");
    }
    bool isInputReadOnly() const noexcept override { return true; }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("alpha"), QStringLiteral("递归权重 α"),
             QStringLiteral("新帧权重（0.05~1.0，越小历史平滑越强）"),
             ParameterKind::Double, 0.25, 0.05, 1.0, 0.05, 2, {}, {}, {}},
            {QStringLiteral("adaptiveMotion"), QStringLiteral("启用运动自适应防拖影"),
             QStringLiteral("帧间灰度突变超过阈值时自动增大 α 防止拖影"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}},
            {QStringLiteral("motionThresholdNorm"), QStringLiteral("运动检测阈值（归一化）"),
             QStringLiteral("相对动态范围的帧间差异阈值"),
             ParameterKind::Double, 0.06, 0.01, 0.40, 0.01, 2, {}, {}, {}},
            {QStringLiteral("motionBoost"), QStringLiteral("运动响应倍率"),
             QStringLiteral("检测到运动区域时的 α 放大倍数"),
             ParameterKind::Double, 3.0, 1.0, 8.0, 0.5, 1, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        // When invoked on a single static image without a stack, apply a 1-frame pass
        // cleanly (multi-frame stacks & live stream call TemporalRecursiveFilter directly).
        TemporalRecursiveFilter::Options opts;
        opts.alpha = std::clamp(params.value(QStringLiteral("alpha"), 0.25).toDouble(), 0.05, 1.0);
        opts.adaptiveMotion = params.value(QStringLiteral("adaptiveMotion"), true).toBool();
        opts.motionThresholdNorm =
            std::clamp(params.value(QStringLiteral("motionThresholdNorm"), 0.06).toDouble(),
                       0.01, 0.40);
        opts.motionBoostFactor =
            std::clamp(params.value(QStringLiteral("motionBoost"), 3.0).toDouble(), 1.0, 8.0);
        return TemporalRecursiveFilter::processStack({input}, opts, ctx);
    }
};

} // namespace

// ============================================================================
// TemporalRecursiveFilter implementation
// ============================================================================

void TemporalRecursiveFilter::reset() {
    accumulator32F_.release();
    lastDepth_ = -1;
    frameCount_ = 0;
}

cv::Mat TemporalRecursiveFilter::pushFrame(const cv::Mat &frame) {
    if (frame.empty()) return {};
    const double maxVal = dynamicRangeMax(frame);
    cv::Mat f32;
    frame.convertTo(f32, CV_32F, 1.0 / maxVal);

    if (accumulator32F_.empty() ||
        accumulator32F_.size() != f32.size() ||
        lastDepth_ != frame.depth()) {
        accumulator32F_ = f32.clone();
        lastDepth_ = frame.depth();
        frameCount_ = 1;
        return frame.clone();
    }

    const double baseAlpha = std::clamp(options_.alpha, 0.02, 1.0);
    if (!options_.adaptiveMotion) {
        cv::accumulateWeighted(f32, accumulator32F_, baseAlpha);
    } else {
        // Spatially smooth signed frame difference before abs so zero-mean random noise
        // cancels by ~5x while true moving edges/objects preserve full step amplitude!
        cv::Mat signedDiff = f32 - accumulator32F_;
        cv::Mat smoothDiff, absDiff, motionMask;
        cv::blur(signedDiff, smoothDiff, cv::Size(5, 5), cv::Point(-1, -1),
                 cv::BORDER_REFLECT_101);
        absDiff = cv::abs(smoothDiff);
        cv::threshold(absDiff, motionMask, options_.motionThresholdNorm, 1.0, cv::THRESH_BINARY);
        const float boostedAlpha = static_cast<float>(
            std::min(1.0, baseAlpha * std::max(1.0, options_.motionBoostFactor)));
        const float normalAlpha = static_cast<float>(baseAlpha);
        // alphaMap = normalAlpha + (boostedAlpha - normalAlpha) * motionMask
        cv::Mat alphaMap = motionMask * (boostedAlpha - normalAlpha) + normalAlpha;
        accumulator32F_ = alphaMap.mul(f32) + (1.0f - alphaMap).mul(accumulator32F_);
    }
    ++frameCount_;

    cv::Mat clamped;
    cv::threshold(accumulator32F_, clamped, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(clamped, clamped, 1.0, 1.0, cv::THRESH_TRUNC);
    cv::Mat out;
    clamped.convertTo(out, frame.depth(), maxVal);
    return out;
}

FilterExecutionResult TemporalRecursiveFilter::processStack(
    const std::vector<cv::Mat> &frames,
    const Options &opts,
    const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("denoise.recursive");
    res.algorithmName = QStringLiteral("多帧递归滤波");
    if (frames.empty() || frames.front().empty()) {
        res.errorMessage = QStringLiteral("多帧序列为空");
        return res;
    }
    TemporalRecursiveFilter filter(opts);
    cv::Mat lastOut;
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        lastOut = filter.pushFrame(frames[i]);
        ctx.reportProgress(static_cast<int>(((i + 1) * 100) / frames.size()));
    }
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(frames.front());
    res.sigmaAfter = estimateNoiseSigma(lastOut);
    res.outputMat = std::move(lastOut);
    if (!ctx.skipQImageCopy) {
        res.outputImage = cvMatToQImageCopy(res.outputMat);
    }
    res.ok = !res.outputMat.empty();
    res.summary = QStringLiteral("多帧递归滤波（%1 帧）· %2 ms · σ: %3 → %4")
                      .arg(frames.size())
                      .arg(res.elapsedMs, 0, 'f', 1)
                      .arg(res.sigmaBefore, 0, 'f', 1)
                      .arg(res.sigmaAfter, 0, 'f', 1);
    return res;
}

// ============================================================================
// LiveSlidingAverageFilter implementation
// ============================================================================

LiveSlidingAverageFilter::LiveSlidingAverageFilter(int windowSize)
    : windowSize_(std::clamp(windowSize, 2, 64)) {}

void LiveSlidingAverageFilter::setWindowSize(int windowSize) {
    const int clamped = std::clamp(windowSize, 2, 64);
    if (clamped == windowSize_) return;
    windowSize_ = clamped;
    while (static_cast<int>(ring_.size()) > windowSize_) {
        cv::Mat oldest64;
        ring_.front().convertTo(oldest64, CV_64F);
        sum64F_ -= oldest64;
        ring_.pop_front();
    }
}

void LiveSlidingAverageFilter::reset() {
    ring_.clear();
    sum64F_.release();
    lastDepth_ = -1;
    lastSize_ = {};
}

cv::Mat LiveSlidingAverageFilter::pushFrame(const cv::Mat &frame) {
    if (frame.empty()) return {};
    if (lastDepth_ != frame.depth() || lastSize_ != frame.size() || sum64F_.empty()) {
        ring_.clear();
        lastDepth_ = frame.depth();
        lastSize_ = frame.size();
        sum64F_ = cv::Mat::zeros(frame.size(), CV_64F);
    }
    cv::Mat cur = frame.clone();
    cv::Mat cur64;
    cur.convertTo(cur64, CV_64F);
    sum64F_ += cur64;
    ring_.push_back(std::move(cur));

    while (static_cast<int>(ring_.size()) > windowSize_) {
        cv::Mat oldest64;
        ring_.front().convertTo(oldest64, CV_64F);
        sum64F_ -= oldest64;
        ring_.pop_front();
    }
    cv::Mat avg64 = sum64F_ / static_cast<double>(std::max<std::size_t>(1, ring_.size()));
    const double maxVal = dynamicRangeMax(frame);
    cv::threshold(avg64, avg64, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(avg64, avg64, maxVal, maxVal, cv::THRESH_TRUNC);
    cv::Mat out;
    avg64.convertTo(out, frame.depth());
    return out;
}

// ============================================================================
// ImageFilterRegistry
// ============================================================================

ImageFilterRegistry::ImageFilterRegistry() {
    registerBuiltinDenoisingAlgorithms(*this);
    registerBuiltinEnhancementAlgorithms(*this);
    registerBuiltinCalibrationAlgorithms(*this);
    registerBuiltinFrequencyAlgorithms(*this);
    registerBuiltinItkAlgorithms(*this);
}

ImageFilterRegistry &ImageFilterRegistry::instance() {
    static ImageFilterRegistry reg;
    return reg;
}

void ImageFilterRegistry::registerAlgorithm(
    std::shared_ptr<IImageFilterAlgorithm> algorithm) {
    if (!algorithm) return;
    for (auto &existing : algorithms_) {
        if (existing->id() == algorithm->id()) {
            existing = std::move(algorithm);
            return;
        }
    }
    algorithms_.push_back(std::move(algorithm));
}

bool ImageFilterRegistry::unregisterAlgorithm(const QString &id) {
    const auto prevSize = algorithms_.size();
    algorithms_.erase(
        std::remove_if(algorithms_.begin(), algorithms_.end(),
                       [&id](const auto &algo) { return algo && algo->id() == id; }),
        algorithms_.end());
    return algorithms_.size() != prevSize;
}

std::vector<std::shared_ptr<IImageFilterAlgorithm>> ImageFilterRegistry::all() const {
    return algorithms_;
}

std::shared_ptr<IImageFilterAlgorithm> ImageFilterRegistry::find(
    const QString &id) const {
    for (const auto &a : algorithms_) {
        if (a->id() == id) return a;
    }
    return nullptr;
}

void registerBuiltinDenoisingAlgorithms(ImageFilterRegistry &registry) {
    registry.registerAlgorithm(std::make_shared<MeanFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<GaussianFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<MedianFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<BilateralFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<GuidedFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<NonLocalMeansAlgo>());
    registry.registerAlgorithm(std::make_shared<AnisotropicDiffusionAlgo>());
    registry.registerAlgorithm(std::make_shared<WienerFilterAlgo>());
    registry.registerAlgorithm(std::make_shared<WaveletDenoiseAlgo>());
    registry.registerAlgorithm(std::make_shared<Bm3dDenoiseAlgo>());
    registry.registerAlgorithm(std::make_shared<TotalVariationDenoiseAlgo>());
    registry.registerAlgorithm(std::make_shared<MultiFrameRecursiveAlgo>());
}

} // namespace ct::proc
