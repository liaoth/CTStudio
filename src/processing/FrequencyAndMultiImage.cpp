#include "processing/FrequencyAndMultiImage.h"
#include "processing/CvQtBridge.h"

#include <opencv2/calib3d.hpp>
#include <opencv2/features2d.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/photo.hpp>
#include <opencv2/video.hpp>
#ifdef CT_HAVE_OPENCV_STITCHING
#include <opencv2/stitching.hpp>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <limits>
#include <numeric>
#include <vector>

namespace ct::proc {
namespace {

using Clock = std::chrono::steady_clock;

double elapsedMsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

void fftShift(cv::Mat &mag) {
    if (mag.empty() || (mag.rows <= 1 && mag.cols <= 1)) return;
    // Full 2D circular shift by (floor(rows/2), floor(cols/2)) so both odd and even
    // DFT dimensions move DC (0,0) -> (cols/2, rows/2) and negative freq (N-1,0) -> (cols/2-1, rows/2)
    // without leaving the last row/column stranded.
    const int shiftX = mag.cols / 2;
    const int shiftY = mag.rows / 2;
    const int rightW = mag.cols - shiftX;
    const int bottomH = mag.rows - shiftY;

    cv::Mat shifted(mag.size(), mag.type());
    mag(cv::Rect(0, 0, rightW, bottomH))
        .copyTo(shifted(cv::Rect(shiftX, shiftY, rightW, bottomH)));
    if (shiftX > 0) {
        mag(cv::Rect(rightW, 0, shiftX, bottomH))
            .copyTo(shifted(cv::Rect(0, shiftY, shiftX, bottomH)));
    }
    if (shiftY > 0) {
        mag(cv::Rect(0, bottomH, rightW, shiftY))
            .copyTo(shifted(cv::Rect(shiftX, 0, rightW, shiftY)));
    }
    if (shiftX > 0 && shiftY > 0) {
        mag(cv::Rect(rightW, bottomH, shiftX, shiftY))
            .copyTo(shifted(cv::Rect(0, 0, shiftX, shiftY)));
    }
    mag = std::move(shifted);
}

double radialResponse(double d, double d0, FftFilterProfile profile, int order) {
    const double safeD0 = std::max(1e-6, d0);
    switch (profile) {
    case FftFilterProfile::Ideal:
        return (d <= safeD0) ? 1.0 : 0.0;
    case FftFilterProfile::Butterworth:
        return 1.0 / (1.0 + std::pow(d / safeD0, 2.0 * std::clamp(order, 1, 8)));
    case FftFilterProfile::Gaussian:
        return std::exp(-(d * d) / (2.0 * safeD0 * safeD0));
    }
    return 1.0;
}

// Estimate 2D translation (dx, dy) of image `b` relative to image `a` where
// `b` is expected to be shifted roughly near `(initDx, initDy)`.
// Uses phase correlation inside the overlapping strip + optional AKAZE RANSAC fallback.
cv::Point2d estimatePairOffset(const cv::Mat &a,
                               const cv::Mat &b,
                               const cv::Point2d &initShift,
                               bool *usedFallback = nullptr) {
    if (usedFallback) *usedFallback = false;
    cv::Mat a32, b32;
    const double maxA = dynamicRangeMax(a);
    const double maxB = dynamicRangeMax(b);
    a.convertTo(a32, CV_32F, 1.0 / maxA);
    b.convertTo(b32, CV_32F, 1.0 / maxB);

    // Compute overlapping crop around initial shift hypothesis
    const int ix = static_cast<int>(std::lround(initShift.x));
    const int iy = static_cast<int>(std::lround(initShift.y));
    const int ax0 = std::max(0, ix);
    const int ay0 = std::max(0, iy);
    const int ax1 = std::min(a.cols, ix + b.cols);
    const int ay1 = std::min(a.rows, iy + b.rows);
    const int ow = ax1 - ax0;
    const int oh = ay1 - ay0;

    if (ow >= 24 && oh >= 24) {
        const cv::Rect roiA(ax0, ay0, ow, oh);
        const cv::Rect roiB(ax0 - ix, ay0 - iy, ow, oh);
        cv::Mat patchA = a32(roiA);
        cv::Mat patchB = b32(roiB);
        cv::Mat hann;
        cv::createHanningWindow(hann, patchA.size(), CV_32F);
        double response = 0.0;
        const cv::Point2d delta = cv::phaseCorrelate(patchA, patchB, hann, &response);
        if (response > 0.08 &&
            std::abs(delta.x) < ow * 0.45 &&
            std::abs(delta.y) < oh * 0.45) {
            // phaseCorrelate(src1, src2) returns shift from src1 to src2, so b is at init - delta
            return cv::Point2d(static_cast<double>(ix) - delta.x,
                               static_cast<double>(iy) - delta.y);
        }
    }

    // Fallback: AKAZE feature matching + median translation
    cv::Mat a8, b8;
    cv::normalize(a32, a8, 0, 255, cv::NORM_MINMAX, CV_8U);
    cv::normalize(b32, b8, 0, 255, cv::NORM_MINMAX, CV_8U);
    auto detector = cv::AKAZE::create();
    std::vector<cv::KeyPoint> kpA, kpB;
    cv::Mat descA, descB;
    detector->detectAndCompute(a8, cv::noArray(), kpA, descA);
    detector->detectAndCompute(b8, cv::noArray(), kpB, descB);
    if (!descA.empty() && !descB.empty() && kpA.size() >= 6 && kpB.size() >= 6) {
        cv::BFMatcher matcher(cv::NORM_HAMMING);
        std::vector<std::vector<cv::DMatch>> knn;
        matcher.knnMatch(descA, descB, knn, 2);
        std::vector<double> dxs, dys;
        for (const auto &pair : knn) {
            if (pair.size() == 2 && pair[0].distance < 0.75f * pair[1].distance) {
                const auto &pa = kpA[static_cast<std::size_t>(pair[0].queryIdx)].pt;
                const auto &pb = kpB[static_cast<std::size_t>(pair[0].trainIdx)].pt;
                dxs.push_back(pa.x - pb.x);
                dys.push_back(pa.y - pb.y);
            }
        }
        if (dxs.size() >= 4) {
            const std::size_t mid = dxs.size() / 2;
            std::nth_element(dxs.begin(), dxs.begin() + static_cast<std::ptrdiff_t>(mid), dxs.end());
            std::nth_element(dys.begin(), dys.begin() + static_cast<std::ptrdiff_t>(mid), dys.end());
            if (usedFallback) *usedFallback = true;
            return cv::Point2d(dxs[mid], dys[mid]);
        }
    }

    if (usedFallback) *usedFallback = true;
    return initShift;
}

// 16-bit / CV_32F multi-band Laplacian pyramid blend of two masked images on same canvas
cv::Mat multiBandBlendPair32F(const cv::Mat &canvasImg,
                              const cv::Mat &canvasMask,
                              const cv::Mat &tileImg,
                              const cv::Mat &tileMask,
                              int levels = 4) {
    // Distance-transform seam mask where both exist -> smooth Voronoi split
    cv::Mat overlap = canvasMask & tileMask;
    if (cv::countNonZero(overlap) == 0) {
        cv::Mat out = canvasImg.clone();
        tileImg.copyTo(out, tileMask);
        return out;
    }

    cv::Mat distA, distB;
    cv::distanceTransform(canvasMask, distA, cv::DIST_L2, 3);
    cv::distanceTransform(tileMask, distB, cv::DIST_L2, 3);

    cv::Mat weightA(canvasImg.size(), CV_32FC1, cv::Scalar(0.0f));
    for (int y = 0; y < canvasImg.rows; ++y) {
        const auto *mA = canvasMask.ptr<std::uint8_t>(y);
        const auto *mB = tileMask.ptr<std::uint8_t>(y);
        const float *dA = distA.ptr<float>(y);
        const float *dB = distB.ptr<float>(y);
        float *wRow = weightA.ptr<float>(y);
        for (int x = 0; x < canvasImg.cols; ++x) {
            if (mA[x] && !mB[x]) wRow[x] = 1.0f;
            else if (!mA[x] && mB[x]) wRow[x] = 0.0f;
            else if (mA[x] && mB[x]) {
                wRow[x] = (dA[x] >= dB[x]) ? 1.0f : 0.0f;
            }
        }
    }

    // Fill invalid outside regions with nearest image to avoid black bleed across pyramid
    cv::Mat imgA = canvasImg.clone();
    cv::Mat imgB = tileImg.clone();
    tileImg.copyTo(imgA, (~canvasMask) & tileMask);
    canvasImg.copyTo(imgB, (~tileMask) & canvasMask);

    const int maxL = std::max(1, static_cast<int>(std::floor(std::log2(std::min(imgA.cols, imgA.rows)))) - 3);
    const int L = std::clamp(levels, 1, maxL);

    std::vector<cv::Mat> gA{imgA}, gB{imgB}, gW{weightA};
    for (int l = 0; l < L; ++l) {
        cv::Mat dA2, dB2, dW2;
        cv::pyrDown(gA.back(), dA2);
        cv::pyrDown(gB.back(), dB2);
        cv::pyrDown(gW.back(), dW2);
        gA.push_back(std::move(dA2));
        gB.push_back(std::move(dB2));
        gW.push_back(std::move(dW2));
    }

    cv::Mat blended = gW.back().mul(gA.back()) + (1.0f - gW.back()).mul(gB.back());
    for (int l = L - 1; l >= 0; --l) {
        cv::Mat upA, upB, upBlend;
        cv::pyrUp(gA[static_cast<std::size_t>(l + 1)], upA, gA[static_cast<std::size_t>(l)].size());
        cv::pyrUp(gB[static_cast<std::size_t>(l + 1)], upB, gB[static_cast<std::size_t>(l)].size());
        cv::Mat lapA = gA[static_cast<std::size_t>(l)] - upA;
        cv::Mat lapB = gB[static_cast<std::size_t>(l)] - upB;
        const cv::Mat &w = gW[static_cast<std::size_t>(l)];
        cv::Mat lapBlend = w.mul(lapA) + (1.0f - w).mul(lapB);
        cv::pyrUp(blended, upBlend, lapBlend.size());
        blended = upBlend + lapBlend;
    }

    // Zero out pixels covered by neither mask
    cv::Mat validUnion = canvasMask | tileMask;
    cv::Mat finalOut = cv::Mat::zeros(blended.size(), CV_32FC1);
    blended.copyTo(finalOut, validUnion);
    return finalOut;
}

} // namespace

// ============================================================================
// FFT Frequency-Domain Filter Implementation
// ============================================================================

FftSpectrumPreview computeFftSpectrumPreview(const cv::Mat &src, bool logScale) {
    FftSpectrumPreview out;
    if (src.empty()) return out;

    const double maxVal = dynamicRangeMax(src);
    cv::Mat f64;
    src.convertTo(f64, CV_64F, 1.0 / maxVal);
    const int optH = cv::getOptimalDFTSize(f64.rows);
    const int optW = cv::getOptimalDFTSize(f64.cols);
    cv::Mat padded;
    cv::copyMakeBorder(f64, padded, 0, optH - f64.rows, 0, optW - f64.cols, cv::BORDER_REFLECT_101);

    cv::Mat planes[] = {padded, cv::Mat::zeros(padded.size(), CV_64F)};
    cv::Mat complexI;
    cv::merge(planes, 2, complexI);
    cv::dft(complexI, complexI);
    cv::split(complexI, planes);

    cv::Mat mag;
    cv::magnitude(planes[0], planes[1], mag);
    if (logScale) {
        mag += 1.0;
        cv::log(mag, mag);
    }
    fftShift(mag);

    cv::Mat mag8;
    cv::normalize(mag, mag8, 0.0, 255.0, cv::NORM_MINMAX, CV_8UC1);
    out.magnitudeImage = cvMatToQImageCopy(mag8);
    out.paddedWidth = optW;
    out.paddedHeight = optH;
    return out;
}

FilterExecutionResult applyFftFilter(const cv::Mat &input,
                                     const FftFilterOptions &opts,
                                     const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("freq.fft");
    res.algorithmName = QStringLiteral("FFT 频域滤波");
    if (input.empty()) {
        res.errorMessage = QStringLiteral("输入图像为空");
        return res;
    }

    const double maxVal = dynamicRangeMax(input);
    cv::Mat f64;
    input.convertTo(f64, CV_64F, 1.0 / maxVal);
    const int optH = cv::getOptimalDFTSize(f64.rows);
    const int optW = cv::getOptimalDFTSize(f64.cols);
    cv::Mat padded;
    cv::copyMakeBorder(f64, padded, 0, optH - f64.rows, 0, optW - f64.cols, cv::BORDER_REFLECT_101);
    ctx.reportProgress(20);

    cv::Mat planes[] = {padded, cv::Mat::zeros(padded.size(), CV_64F)};
    cv::Mat complexI;
    cv::merge(planes, 2, complexI);
    cv::dft(complexI, complexI);
    cv::split(complexI, planes);
    ctx.reportProgress(45);

    const double halfDiag = std::hypot(optW * 0.5, optH * 0.5);
    const double d0 = std::clamp(opts.d0Norm, 0.005, 0.95) * halfDiag;
    const double d1 = std::max(d0 + 2.0, std::clamp(opts.d1Norm, 0.01, 0.99) * halfDiag);
    const double minDim = static_cast<double>(std::min(optW, optH));

    // Precompute notch coordinates in unshifted DFT frequency indices
    struct PixelNotch {
        double u = 0.0;
        double v = 0.0;
        double r = 4.0;
    };
    std::vector<PixelNotch> pNotches;
    pNotches.reserve(opts.notches.size());
    for (const auto &np : opts.notches) {
        pNotches.push_back({np.uNorm * optW, np.vNorm * optH,
                            std::max(1.5, np.radiusNorm * minDim)});
    }

    for (int y = 0; y < optH; ++y) {
        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        const double fy = (y <= optH / 2) ? static_cast<double>(y) : static_cast<double>(y - optH);
        auto *reRow = planes[0].ptr<double>(y);
        auto *imRow = planes[1].ptr<double>(y);
        for (int x = 0; x < optW; ++x) {
            const double fx = (x <= optW / 2) ? static_cast<double>(x) : static_cast<double>(x - optW);
            const double d = std::hypot(fx, fy);

            double H = 1.0;
            switch (opts.type) {
            case FftFilterType::Lowpass:
                H = radialResponse(d, d0, opts.profile, opts.butterworthOrder);
                break;
            case FftFilterType::Highpass:
                H = 1.0 - radialResponse(d, d0, opts.profile, opts.butterworthOrder);
                break;
            case FftFilterType::Bandpass: {
                const double lpHigh = radialResponse(d, d1, opts.profile, opts.butterworthOrder);
                const double lpLow = radialResponse(d, d0, opts.profile, opts.butterworthOrder);
                H = std::clamp(lpHigh - lpLow, 0.0, 1.0);
                break;
            }
            case FftFilterType::Bandstop: {
                const double lpHigh = radialResponse(d, d1, opts.profile, opts.butterworthOrder);
                const double lpLow = radialResponse(d, d0, opts.profile, opts.butterworthOrder);
                H = std::clamp(1.0 - (lpHigh - lpLow), 0.0, 1.0);
                break;
            }
            case FftFilterType::NotchOnly:
                H = 1.0;
                break;
            }

            // Conjugate-symmetric notch rejection pairs (u, v) and (-u, -v)
            for (const auto &n : pNotches) {
                const double dPos = std::hypot(fx - n.u, fy - n.v);
                const double dNeg = std::hypot(fx + n.u, fy + n.v);
                const double hPos = 1.0 - radialResponse(dPos, n.r, opts.profile, opts.butterworthOrder);
                const double hNeg = 1.0 - radialResponse(dNeg, n.r, opts.profile, opts.butterworthOrder);
                H *= (hPos * hNeg);
            }

            if (opts.preserveDc && x == 0 && y == 0) {
                H = 1.0;
            }
            reRow[x] *= H;
            imRow[x] *= H;
        }
    }
    ctx.reportProgress(75);

    cv::merge(planes, 2, complexI);
    cv::idft(complexI, complexI, cv::DFT_SCALE | cv::DFT_REAL_OUTPUT);
    cv::Mat out64 = complexI(cv::Rect(0, 0, input.cols, input.rows)).clone();

    cv::threshold(out64, out64, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(out64, out64, 1.0, 1.0, cv::THRESH_TRUNC);
    out64.convertTo(res.outputMat, input.depth(), maxVal);
    if (!ctx.skipQImageCopy) {
        res.outputImage = cvMatToQImageCopy(res.outputMat);
    }
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(input);
    res.sigmaAfter = estimateNoiseSigma(res.outputMat);
    res.ok = !res.outputMat.empty();
    res.summary = QStringLiteral("FFT 频域滤波（%1 陷波点）· %2 ms")
                      .arg(opts.notches.size())
                      .arg(res.elapsedMs, 0, 'f', 1);
    ctx.reportProgress(100);
    return res;
}

namespace {

class FftFilterAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("freq.fft"); }
    QString displayName() const override { return QStringLiteral("FFT 频域滤波"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("频域与形态学"); }
    QString iconName() const override { return QStringLiteral("pulse"); }
    bool exposeInGenericRibbon() const override { return false; } // Opened via interactive FftFilterDialog
    bool isInputReadOnly() const noexcept override { return true; }
    QString description() const override {
        return QStringLiteral("2D 傅里叶频域低通/高通/带通/带阻与共轭对称陷波滤波，支持 2D 频谱图交互点选去周期条纹。");
    }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("type"), QStringLiteral("滤波器类型"), QStringLiteral("频域传递函数类型"),
             ParameterKind::Enum, QStringLiteral("lowpass"), 0, 4, 1, 0, {},
             {QStringLiteral("低通"), QStringLiteral("高通"), QStringLiteral("带通"),
              QStringLiteral("带阻"), QStringLiteral("仅陷波")},
             {QStringLiteral("lowpass"), QStringLiteral("highpass"), QStringLiteral("bandpass"),
              QStringLiteral("bandstop"), QStringLiteral("notch")}},
            {QStringLiteral("profile"), QStringLiteral("滚降特性"), QStringLiteral("频域过渡函数形状"),
             ParameterKind::Enum, QStringLiteral("butterworth"), 0, 2, 1, 0, {},
             {QStringLiteral("巴特沃斯"), QStringLiteral("高斯"), QStringLiteral("理想")},
             {QStringLiteral("butterworth"), QStringLiteral("gaussian"), QStringLiteral("ideal")}},
            {QStringLiteral("d0Norm"), QStringLiteral("截止频率 D0"), QStringLiteral("相对半对角线半径"),
             ParameterKind::Double, 0.25, 0.01, 0.90, 0.02, 3, {}, {}, {}},
            {QStringLiteral("d1Norm"), QStringLiteral("上截止频率 D1"), QStringLiteral("带通/带阻上界"),
             ParameterKind::Double, 0.45, 0.02, 0.98, 0.02, 3, {}, {}, {}},
            {QStringLiteral("order"), QStringLiteral("巴特沃斯阶数"), QStringLiteral("过渡陡峭度"),
             ParameterKind::Int, 2, 1, 8, 1, 0, QStringLiteral("阶"), {}, {}},
            {QStringLiteral("preserveDc"), QStringLiteral("保留直流分量"), QStringLiteral("保持图像平均亮度"),
             ParameterKind::Bool, true, 0, 1, 1, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        FftFilterOptions opts;
        const QString t = params.value(QStringLiteral("type"), QStringLiteral("lowpass")).toString();
        if (t == QStringLiteral("highpass")) opts.type = FftFilterType::Highpass;
        else if (t == QStringLiteral("bandpass")) opts.type = FftFilterType::Bandpass;
        else if (t == QStringLiteral("bandstop")) opts.type = FftFilterType::Bandstop;
        else if (t == QStringLiteral("notch")) opts.type = FftFilterType::NotchOnly;
        else opts.type = FftFilterType::Lowpass;

        const QString p = params.value(QStringLiteral("profile"), QStringLiteral("butterworth")).toString();
        if (p == QStringLiteral("gaussian")) opts.profile = FftFilterProfile::Gaussian;
        else if (p == QStringLiteral("ideal")) opts.profile = FftFilterProfile::Ideal;
        else opts.profile = FftFilterProfile::Butterworth;

        opts.d0Norm = params.value(QStringLiteral("d0Norm"), 0.25).toDouble();
        opts.d1Norm = params.value(QStringLiteral("d1Norm"), 0.45).toDouble();
        opts.butterworthOrder = params.value(QStringLiteral("order"), 2).toInt();
        opts.preserveDc = params.value(QStringLiteral("preserveDc"), true).toBool();
        return applyFftFilter(input, opts, ctx);
    }
};

} // namespace

void registerBuiltinFrequencyAlgorithms(ImageFilterRegistry &registry) {
    registry.registerAlgorithm(std::make_shared<FftFilterAlgo>());
}

// ============================================================================
// HDR Image Fusion Implementation
// ============================================================================

FilterExecutionResult fuseHdrImages(const std::vector<cv::Mat> &frames,
                                    const HdrFusionOptions &opts,
                                    const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("fusion.hdr");
    res.algorithmName = QStringLiteral("HDR 图像融合");
    if (frames.size() < 2) {
        res.errorMessage = QStringLiteral("HDR 融合至少需要 2 幅同尺寸多曝光/多 kV 图像");
        return res;
    }

    const cv::Mat *firstValid = nullptr;
    for (const auto &f : frames) {
        if (!f.empty()) {
            firstValid = &f;
            break;
        }
    }
    if (!firstValid) {
        res.errorMessage = QStringLiteral("有效输入图像为空");
        return res;
    }
    const cv::Size sz = firstValid->size();
    const int depth = firstValid->depth();
    const double maxVal = dynamicRangeMax(*firstValid);

    std::vector<cv::Mat> valid;
    for (const auto &f : frames) {
        if (!f.empty() && f.size() == sz && f.depth() == depth) {
            if (f.channels() == 1) {
                valid.push_back(f);
            } else {
                cv::Mat g;
                cv::cvtColor(f, g, f.channels() == 4 ? cv::COLOR_BGRA2GRAY : cv::COLOR_BGR2GRAY);
                valid.push_back(std::move(g));
            }
        }
    }
    if (valid.size() < 2) {
        res.errorMessage = QStringLiteral("有效同尺寸、同位深输入图像不足 2 幅");
        return res;
    }

    if (opts.mode == HdrFusionMode::MertensExposureFusion) {
        ctx.reportProgress(20);
        // OpenCV MergeMertens works on 8-bit 3-channel images; compute Mertens exposure
        // fusion weights on normalized 8-bit luminance, and also support direct OpenCV MergeMertens
        // followed by lossless 16-bit output conversion.
        std::vector<cv::Mat> bgr8;
        bgr8.reserve(valid.size());
        for (const auto &f : valid) {
            cv::Mat u8, c3;
            f.convertTo(u8, CV_8U, 255.0 / maxVal);
            cv::cvtColor(u8, c3, cv::COLOR_GRAY2BGR);
            bgr8.push_back(std::move(c3));
        }
        auto merge = cv::createMergeMertens(
            static_cast<float>(opts.mertensContrastWeight),
            0.0f,
            static_cast<float>(opts.mertensExposureWeight));
        cv::Mat fused32C3;
        merge->process(bgr8, fused32C3);
        ctx.reportProgress(80);
        cv::Mat fusedGray;
        cv::cvtColor(fused32C3, fusedGray, cv::COLOR_BGR2GRAY);
        double minV = 0.0, maxV = 0.0;
        cv::minMaxLoc(fusedGray, &minV, &maxV);
        if (maxV - minV > 1e-6) {
            fusedGray = (fusedGray - minV) / (maxV - minV);
        }
        cv::threshold(fusedGray, fusedGray, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(fusedGray, fusedGray, 1.0, 1.0, cv::THRESH_TRUNC);
        fusedGray.convertTo(res.outputMat, depth, maxVal);
    } else {
        // Industrial 16-bit lossless radiance-weighted fusion:
        // Automatically estimate relative exposure ratios if not provided by user
        const std::size_t n = valid.size();
        std::vector<cv::Mat> f32s(n);
        std::vector<double> exposures(n, 1.0);
        for (std::size_t i = 0; i < n; ++i) {
            valid[i].convertTo(f32s[i], CV_32F, 1.0 / maxVal);
            if (i < opts.exposureWeights.size() && opts.exposureWeights[i] > 1e-6) {
                exposures[i] = opts.exposureWeights[i];
            } else {
                // Estimate relative exposure from mid-range mean (excluding saturated/dark extremes)
                cv::Mat midMask = (f32s[i] > opts.darkFloorNorm) & (f32s[i] < opts.saturationCeilNorm);
                const double m = (cv::countNonZero(midMask) > 32)
                                     ? cv::mean(f32s[i], midMask)[0]
                                     : std::max(0.01, cv::mean(f32s[i])[0]);
                exposures[i] = std::max(0.01, m);
            }
        }
        // Normalize exposures around median exposure = 1.0
        std::vector<double> sortedExp = exposures;
        std::sort(sortedExp.begin(), sortedExp.end());
        const double refExp = std::max(1e-6, sortedExp[n / 2]);
        for (double &e : exposures) e /= refExp;
        ctx.reportProgress(30);

        cv::Mat num = cv::Mat::zeros(sz, CV_64F);
        cv::Mat den = cv::Mat::zeros(sz, CV_64F);
        const double darkF = std::clamp(opts.darkFloorNorm, 0.0, 0.3);
        const double satC = std::clamp(opts.saturationCeilNorm, 0.6, 1.0);
        const double midC = 0.5 * (darkF + satC);
        const double halfSpan = std::max(0.1, 0.5 * (satC - darkF));

        for (std::size_t i = 0; i < n; ++i) {
            if (ctx.isCanceled()) {
                res.canceled = true;
                res.errorMessage = QStringLiteral("操作已取消");
                return res;
            }
            const double expRatio = exposures[i];
            const cv::Mat &img = f32s[i];
            for (int y = 0; y < sz.height; ++y) {
                const float *row = img.ptr<float>(y);
                double *nRow = num.ptr<double>(y);
                double *dRow = den.ptr<double>(y);
                for (int x = 0; x < sz.width; ++x) {
                    const double v = static_cast<double>(row[x]);
                    // Smooth hat weight peaking in well-exposed linear zone, decaying at dark/sat
                    double w = 1e-4;
                    if (v > darkF && v < satC) {
                        const double z = (v - midC) / halfSpan;
                        w = std::max(1e-3, std::exp(-2.0 * z * z)) * expRatio;
                    }
                    const double radiance = v / expRatio;
                    nRow[x] += w * radiance;
                    dRow[x] += w;
                }
            }
            ctx.reportProgress(30 + static_cast<int>(((i + 1) * 45) / n));
        }

        cv::Mat hdr64;
        cv::divide(num, den + 1e-12, hdr64);

        // Apply selected industrial tone-compression curve while preserving full 16-bit depth
        cv::Mat mapped64;
        if (opts.toneCurve == HdrToneCurve::LogCompress) {
            double minV = 0.0, maxV = 0.0;
            cv::minMaxLoc(hdr64, &minV, &maxV);
            const double scale = 1.0 / std::max(1e-6, maxV - minV);
            cv::Mat norm = (hdr64 - minV) * scale;
            const double k = std::clamp(opts.toneGamma * 8.0, 1.0, 40.0);
            cv::log(1.0 + k * norm, mapped64);
            mapped64 /= std::log(1.0 + k);
        } else if (opts.toneCurve == HdrToneCurve::Reinhard) {
            double minV = 0.0, maxV = 0.0;
            cv::minMaxLoc(hdr64, &minV, &maxV);
            cv::Mat norm = (hdr64 - minV) / std::max(1e-6, maxV - minV);
            const double key = std::clamp(opts.toneGamma * 2.5, 0.25, 10.0);
            cv::Mat scaled = norm * key;
            cv::divide(scaled, scaled + 1.0, mapped64);
            cv::normalize(mapped64, mapped64, 0.0, 1.0, cv::NORM_MINMAX);
        } else if (opts.toneCurve == HdrToneCurve::Drago) {
            // Drago adaptive logarithmic mapping (guard against NaN/Inf on flat/zero radiance)
            cv::Mat hdr32C3;
            cv::Mat hdr32;
            hdr64.convertTo(hdr32, CV_32F);
            cv::patchNaNs(hdr32, 0.0);
            cv::max(hdr32, 0.0f, hdr32);
            double dMin = 0.0, dMax = 0.0;
            cv::minMaxLoc(hdr32, &dMin, &dMax);
            if (dMax - dMin <= 1e-9 || !std::isfinite(dMax)) {
                mapped64 = cv::Mat(hdr64.size(), CV_64F, cv::Scalar(0.5));
            } else {
                cv::cvtColor(hdr32, hdr32C3, cv::COLOR_GRAY2BGR);
                auto drago = cv::createTonemapDrago(static_cast<float>(std::clamp(opts.toneGamma, 0.5, 3.0)), 1.0f, 0.85f);
                cv::Mat tm32C3, tm32;
                drago->process(hdr32C3, tm32C3);
                cv::cvtColor(tm32C3, tm32, cv::COLOR_BGR2GRAY);
                cv::patchNaNs(tm32, 0.0);
                tm32.convertTo(mapped64, CV_64F);
                double tMin = 0.0, tMax = 0.0;
                cv::minMaxLoc(mapped64, &tMin, &tMax);
                if (tMax - tMin > 1e-9 && std::isfinite(tMin) && std::isfinite(tMax)) {
                    cv::normalize(mapped64, mapped64, 0.0, 1.0, cv::NORM_MINMAX);
                } else {
                    mapped64.setTo(0.5);
                }
            }
        } else {
            cv::normalize(hdr64, mapped64, 0.0, 1.0, cv::NORM_MINMAX);
        }

        cv::threshold(mapped64, mapped64, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(mapped64, mapped64, 1.0, 1.0, cv::THRESH_TRUNC);
        mapped64.convertTo(res.outputMat, depth, maxVal);
    }

    res.outputImage = cvMatToQImageCopy(res.outputMat);
    res.elapsedMs = elapsedMsSince(t0);
    res.sigmaBefore = estimateNoiseSigma(valid.front());
    res.sigmaAfter = estimateNoiseSigma(res.outputMat);
    res.ok = !res.outputMat.empty();
    res.summary = QStringLiteral("HDR 图像融合（%1 帧）· %2 ms")
                      .arg(valid.size())
                      .arg(res.elapsedMs, 0, 'f', 1);
    ctx.reportProgress(100);
    return res;
}

// ============================================================================
// 2D Image Stitching Implementation (16-bit Industrial Planar + OpenCV Stitcher)
// ============================================================================

FilterExecutionResult stitchImages(const std::vector<cv::Mat> &frames,
                                   const StitchOptions &opts,
                                   const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("geom.stitch");
    res.algorithmName = QStringLiteral("图像拼接");
    if (frames.size() < 2) {
        res.errorMessage = QStringLiteral("图像拼接至少需要 2 幅图像");
        return res;
    }

    const cv::Mat *firstNonEmpty = nullptr;
    for (const auto &f : frames) {
        if (!f.empty()) {
            firstNonEmpty = &f;
            break;
        }
    }
    if (!firstNonEmpty) {
        res.errorMessage = QStringLiteral("有效输入图像不足 2 幅");
        return res;
    }

    std::vector<cv::Mat> valid;
    const int targetDepth = firstNonEmpty->depth();
    const double targetMax = dynamicRangeMax(*firstNonEmpty);
    for (const auto &f : frames) {
        if (!f.empty()) {
            cv::Mat mono = f;
            if (mono.channels() > 1) {
                cv::cvtColor(mono, mono, mono.channels() == 4 ? cv::COLOR_BGRA2GRAY : cv::COLOR_BGR2GRAY);
            }
            if (mono.depth() == targetDepth) {
                valid.push_back(std::move(mono));
            } else {
                cv::Mat conv;
                const double srcMax = std::max(1e-6, dynamicRangeMax(mono));
                mono.convertTo(conv, targetDepth, targetMax / srcMax);
                valid.push_back(std::move(conv));
            }
        }
    }
    if (valid.size() < 2) {
        res.errorMessage = QStringLiteral("有效输入图像不足 2 幅");
        return res;
    }

    // Mode A: OpenCV cv::Stitcher (SCANS / PANORAMA)
    if (opts.mode == StitchMode::OpenCvScans || opts.mode == StitchMode::OpenCvPanorama) {
#ifdef CT_HAVE_OPENCV_STITCHING
        ctx.reportProgress(15);
        const double maxVal = (targetDepth == CV_16U) ? 65535.0 : 255.0;
        std::vector<cv::Mat> bgrInputs;
        bgrInputs.reserve(valid.size());
        for (const auto &f : valid) {
            cv::Mat u8, c3;
            f.convertTo(u8, CV_8U, 255.0 / maxVal);
            cv::cvtColor(u8, c3, cv::COLOR_GRAY2BGR);
            bgrInputs.push_back(std::move(c3));
        }
        const auto cvMode = (opts.mode == StitchMode::OpenCvScans)
                                ? cv::Stitcher::SCANS
                                : cv::Stitcher::PANORAMA;
        auto stitcher = cv::Stitcher::create(cvMode);
        cv::Mat panoBgr;
        const auto status = stitcher->stitch(bgrInputs, panoBgr);
        ctx.reportProgress(85);
        if (status != cv::Stitcher::OK || panoBgr.empty()) {
            res.errorMessage = QStringLiteral("OpenCV Stitcher 拼接失败（状态码 %1）：重叠区域特征不足，建议改用“工业 16-bit 平面拼接”模式")
                                   .arg(static_cast<int>(status));
            return res;
        }
        cv::Mat panoGray;
        cv::cvtColor(panoBgr, panoGray, cv::COLOR_BGR2GRAY);
        if (targetDepth == CV_16U) {
            panoGray.convertTo(res.outputMat, CV_16U, 257.0);
        } else {
            res.outputMat = std::move(panoGray);
        }
        res.outputImage = cvMatToQImageCopy(res.outputMat);
        res.elapsedMs = elapsedMsSince(t0);
        res.ok = !res.outputMat.empty();
        res.summary = QStringLiteral("OpenCV %1 拼接（%2 幅 → %3×%4）· %5 ms")
                          .arg(opts.mode == StitchMode::OpenCvScans ? QStringLiteral("SCANS") : QStringLiteral("PANORAMA"))
                          .arg(valid.size())
                          .arg(res.outputMat.cols)
                          .arg(res.outputMat.rows)
                          .arg(res.elapsedMs, 0, 'f', 1);
        ctx.reportProgress(100);
        return res;
#else
        res.errorMessage = QStringLiteral("当前构建未启用 OpenCV stitching 模块");
        return res;
#endif
    }

    // Mode B: Industrial 2D DR 16-bit Lossless Planar Stitching (Horizontal / Vertical / Grid)
    const double overlap = std::clamp(opts.overlapHintRatio, 0.05, 0.85);
    const std::size_t n = valid.size();
    const int cols = (opts.mode == StitchMode::Planar16BitGrid)
                         ? std::clamp(opts.gridCols, 1, static_cast<int>(n))
                         : (opts.mode == StitchMode::Planar16BitHorizontal ? static_cast<int>(n) : 1);

    std::vector<cv::Point2d> positions(n, cv::Point2d(0.0, 0.0));
    for (std::size_t i = 1; i < n; ++i) {
        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        const int r = static_cast<int>(i) / cols;
        const int c = static_cast<int>(i) % cols;
        if (c > 0) {
            const std::size_t leftIdx = i - 1;
            const double stepX = opts.useManualStep && std::abs(opts.manualStepX) > 1.0
                                     ? opts.manualStepX
                                     : valid[leftIdx].cols * (1.0 - overlap);
            const cv::Point2d rel = opts.useManualStep
                                        ? cv::Point2d(stepX, 0.0)
                                        : estimatePairOffset(valid[leftIdx], valid[i], cv::Point2d(stepX, 0.0));
            positions[i] = positions[leftIdx] + rel;
        } else if (r > 0) {
            const std::size_t topIdx = static_cast<std::size_t>((r - 1) * cols);
            const double stepY = opts.useManualStep && std::abs(opts.manualStepY) > 1.0
                                     ? opts.manualStepY
                                     : valid[topIdx].rows * (1.0 - overlap);
            const cv::Point2d rel = opts.useManualStep
                                        ? cv::Point2d(0.0, stepY)
                                        : estimatePairOffset(valid[topIdx], valid[i], cv::Point2d(0.0, stepY));
            positions[i] = positions[topIdx] + rel;
        }
        ctx.reportProgress(10 + static_cast<int>((i * 35) / n));
    }

    // Compute global bounding box with overflow-safe finite bounds BEFORE int cast
    double minX = 0.0, minY = 0.0, maxX = 0.0, maxY = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        minX = std::min(minX, positions[i].x);
        minY = std::min(minY, positions[i].y);
        maxX = std::max(maxX, positions[i].x + valid[i].cols);
        maxY = std::max(maxY, positions[i].y + valid[i].rows);
    }
    const double spanW = maxX - minX;
    const double spanH = maxY - minY;
    if (!std::isfinite(spanW) || !std::isfinite(spanH) ||
        spanW <= 0.0 || spanH <= 0.0 ||
        spanW > 32768.0 || spanH > 32768.0 ||
        spanW * spanH > 200000000.0) {
        res.errorMessage = QStringLiteral("拼接结果画布尺寸非法或过大，请检查重叠比例或输入顺序");
        return res;
    }
    const int canvasW = std::max(1, static_cast<int>(std::ceil(spanW)));
    const int canvasH = std::max(1, static_cast<int>(std::ceil(spanH)));

    cv::Mat canvas32 = cv::Mat::zeros(canvasH, canvasW, CV_32FC1);
    cv::Mat canvasMask = cv::Mat::zeros(canvasH, canvasW, CV_8UC1);
    const double maxVal = targetMax;

    for (std::size_t i = 0; i < n; ++i) {
        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        cv::Mat tileF;
        valid[i].convertTo(tileF, CV_32F);
        const double ox = positions[i].x - minX;
        const double oy = positions[i].y - minY;

        cv::Mat M = (cv::Mat_<double>(2, 3) << 1.0, 0.0, ox, 0.0, 1.0, oy);
        cv::Mat warpedTile, warpedMask;
        cv::warpAffine(tileF, warpedTile, M, cv::Size(canvasW, canvasH),
                       cv::INTER_LINEAR, cv::BORDER_CONSTANT, cv::Scalar(0));
        cv::Mat srcOnes(valid[i].size(), CV_8UC1, cv::Scalar(255));
        cv::warpAffine(srcOnes, warpedMask, M, cv::Size(canvasW, canvasH),
                       cv::INTER_NEAREST, cv::BORDER_CONSTANT, cv::Scalar(0));

        if (i == 0) {
            warpedTile.copyTo(canvas32, warpedMask);
            warpedMask.copyTo(canvasMask);
            continue;
        }

        // Optional exposure / gain compensation over overlapping region
        cv::Mat overlapMask = canvasMask & warpedMask;
        if (opts.gainCompensation && cv::countNonZero(overlapMask) > 32) {
            const double meanCanvas = cv::mean(canvas32, overlapMask)[0];
            const double meanTile = cv::mean(warpedTile, overlapMask)[0];
            if (meanTile > 1.0 && meanCanvas > 1.0) {
                const double gain = std::clamp(meanCanvas / meanTile, 0.5, 2.0);
                warpedTile *= static_cast<float>(gain);
            }
        }

        if (opts.blendMode == StitchBlendMode::MultiBandLaplacian) {
            canvas32 = multiBandBlendPair32F(canvas32, canvasMask, warpedTile, warpedMask, 4);
        } else {
            // Smooth linear distance feathering across overlap
            cv::Mat distA, distB;
            cv::distanceTransform(canvasMask, distA, cv::DIST_L2, 3);
            cv::distanceTransform(warpedMask, distB, cv::DIST_L2, 3);
            for (int y = 0; y < canvasH; ++y) {
                const auto *mA = canvasMask.ptr<std::uint8_t>(y);
                const auto *mB = warpedMask.ptr<std::uint8_t>(y);
                const float *dA = distA.ptr<float>(y);
                const float *dB = distB.ptr<float>(y);
                float *cRow = canvas32.ptr<float>(y);
                const float *tRow = warpedTile.ptr<float>(y);
                for (int x = 0; x < canvasW; ++x) {
                    if (mA[x] && mB[x]) {
                        const float denom = dA[x] + dB[x] + 1e-5f;
                        cRow[x] = (cRow[x] * dA[x] + tRow[x] * dB[x]) / denom;
                    } else if (!mA[x] && mB[x]) {
                        cRow[x] = tRow[x];
                    }
                }
            }
        }
        cv::bitwise_or(canvasMask, warpedMask, canvasMask);
        ctx.reportProgress(45 + static_cast<int>(((i + 1) * 50) / n));
    }

    cv::threshold(canvas32, canvas32, 0.0, 0.0, cv::THRESH_TOZERO);
    cv::threshold(canvas32, canvas32, maxVal, maxVal, cv::THRESH_TRUNC);
    canvas32.convertTo(res.outputMat, targetDepth);
    res.outputImage = cvMatToQImageCopy(res.outputMat);
    res.elapsedMs = elapsedMsSince(t0);
    res.ok = !res.outputMat.empty();
    res.summary = QStringLiteral("16-bit 平面拼接（%1 幅 → %2×%3）· %4 ms")
                      .arg(n)
                      .arg(res.outputMat.cols)
                      .arg(res.outputMat.rows)
                      .arg(res.elapsedMs, 0, 'f', 1);
    ctx.reportProgress(100);
    return res;
}

} // namespace ct::proc
