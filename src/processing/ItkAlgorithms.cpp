#include "processing/ItkAlgorithms.h"
#include "processing/CvQtBridge.h"
#include "io/CtImageCodec.h"

#include <opencv2/imgproc.hpp>

#ifdef CT_HAVE_ITK
#include <itkAffineTransform.h>
#include <itkBSplineInterpolateImageFunction.h>
#include <itkBSplineTransform.h>
#include <itkBSplineTransformInitializer.h>
#include <itkCenteredTransformInitializer.h>
#include <itkCommand.h>
#include <itkEuler2DTransform.h>
#include <itkImage.h>
#include <itkImageRegistrationMethodv4.h>
#include <itkImportImageFilter.h>
#include <itkLBFGSBOptimizerv4.h>
#include <itkLinearInterpolateImageFunction.h>
#include <itkMattesMutualInformationImageToImageMetricv4.h>
#include <itkMeanSquaresImageToImageMetricv4.h>
#include <itkMultiThreaderBase.h>
#include <itkRegistrationParameterScalesFromPhysicalShift.h>
#include <itkRegularStepGradientDescentOptimizerv4.h>
#include <itkResampleImageFilter.h>
#include <itkRichardsonLucyDeconvolutionImageFilter.h>
#include <itkTikhonovDeconvolutionImageFilter.h>
#include <itkTranslationTransform.h>
#include <itkVnlFFTImageFilterInitFactory.h>
#include <itkWienerDeconvolutionImageFilter.h>
#endif

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <exception>
#include <mutex>
#include <vector>

namespace ct::proc {
namespace {

using Clock = std::chrono::steady_clock;

double elapsedMsSince(Clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

cv::Mat ensureSingleChannelGray(const cv::Mat &src) {
    if (src.empty()) return {};
    if (src.channels() == 1) return src;
    cv::Mat gray;
    if (src.channels() == 3) {
        cv::cvtColor(src, gray, cv::COLOR_BGR2GRAY);
    } else if (src.channels() == 4) {
        cv::cvtColor(src, gray, cv::COLOR_BGRA2GRAY);
    } else {
        std::vector<cv::Mat> ch;
        cv::split(src, ch);
        gray = ch.empty() ? cv::Mat{} : ch.front();
    }
    return gray;
}

// Build normalized zero-centered odd-sized CV_32F PSF kernel
cv::Mat buildPsfKernel32F(const DeconvolutionOptions &opts, QString *error) {
    if (opts.psfKind == PsfKind::ExternalImage) {
        if (opts.externalPsfPath.trimmed().isEmpty()) {
            if (error) *error = QStringLiteral("外部 PSF 模式需要指定 PSF 图像路径");
            return {};
        }
        io::LoadedCtImage loaded;
        QString loadErr;
        if (!io::loadCtImageFile(opts.externalPsfPath, &loaded, &loadErr) || loaded.image.isNull()) {
            if (error) *error = QStringLiteral("加载 PSF 图像失败：%1").arg(loadErr);
            return {};
        }
        cv::Mat raw = qImageToCvMatCopy(loaded.image);
        cv::Mat k32;
        raw.convertTo(k32, CV_32F);
        // Ensure reasonable odd size <= 65x65
        if (k32.cols > 65 || k32.rows > 65) {
            cv::resize(k32, k32, cv::Size(std::min(65, k32.cols), std::min(65, k32.rows)), 0, 0, cv::INTER_AREA);
        }
        const int kw = (k32.cols | 1);
        const int kh = (k32.rows | 1);
        if (kw != k32.cols || kh != k32.rows) {
            cv::copyMakeBorder(k32, k32, 0, kh - k32.rows, 0, kw - k32.cols, cv::BORDER_CONSTANT, cv::Scalar(0));
        }
        cv::threshold(k32, k32, 0.0, 0.0, cv::THRESH_TOZERO);
        const double s = cv::sum(k32)[0];
        if (s <= 1e-9) {
            if (error) *error = QStringLiteral("外部 PSF 图像能量为零");
            return {};
        }
        k32 /= static_cast<float>(s);
        return k32;
    }

    if (opts.psfKind == PsfKind::LinearMotion) {
        const double len = std::clamp(opts.motionLength, 3.0, 61.0);
        const int sz = std::max(3, (static_cast<int>(std::ceil(len)) + 2) | 1);
        cv::Mat k = cv::Mat::zeros(sz, sz, CV_32FC1);
        const double rad = opts.motionAngleDeg * 3.14159265358979323846 / 180.0;
        const double cx = (sz - 1) * 0.5;
        const double cy = (sz - 1) * 0.5;
        const double half = len * 0.5;
        const cv::Point2d p0(cx - std::cos(rad) * half, cy - std::sin(rad) * half);
        const cv::Point2d p1(cx + std::cos(rad) * half, cy + std::sin(rad) * half);
        const int steps = std::max(16, static_cast<int>(std::ceil(len * 4.0)));
        for (int i = 0; i <= steps; ++i) {
            const double t = static_cast<double>(i) / static_cast<double>(steps);
            const int x = std::clamp(static_cast<int>(std::lround(p0.x + (p1.x - p0.x) * t)), 0, sz - 1);
            const int y = std::clamp(static_cast<int>(std::lround(p0.y + (p1.y - p0.y) * t)), 0, sz - 1);
            k.at<float>(y, x) += 1.0f;
        }
        const double s = cv::sum(k)[0];
        if (s > 1e-9) k /= static_cast<float>(s);
        return k;
    }

    if (opts.psfKind == PsfKind::DiskDefocus) {
        const double r = std::clamp(opts.diskRadius, 1.0, 25.0);
        const int sz = std::max(3, (static_cast<int>(std::ceil(r * 2.0)) + 2) | 1);
        cv::Mat k = cv::Mat::zeros(sz, sz, CV_32FC1);
        const double c = (sz - 1) * 0.5;
        for (int y = 0; y < sz; ++y) {
            for (int x = 0; x < sz; ++x) {
                const double d = std::hypot(x - c, y - c);
                if (d <= r) k.at<float>(y, x) = 1.0f;
            }
        }
        const double s = cv::sum(k)[0];
        if (s > 1e-9) k /= static_cast<float>(s);
        return k;
    }

    // Default: Gaussian focal-spot PSF
    const double sigma = std::clamp(opts.psfSigma, 0.4, 15.0);
    const int radius = std::clamp(static_cast<int>(std::ceil(sigma * 3.0)), 1, 30);
    const int sz = 2 * radius + 1;
    cv::Mat k1d = cv::getGaussianKernel(sz, sigma, CV_32F);
    cv::Mat k2d = k1d * k1d.t();
    const double s = cv::sum(k2d)[0];
    if (s > 1e-9) k2d /= static_cast<float>(s);
    return k2d;
}

#ifdef CT_HAVE_ITK
void ensureItkFactoriesRegistered() {
    static std::once_flag once;
    std::call_once(once, []() {
        itk::VnlFFTImageFilterInitFactory::RegisterFactories();
    });
}

using ItkFloatImage2D = itk::Image<float, 2>;

ItkFloatImage2D::Pointer cvMatToItkFloat(const cv::Mat &srcNorm32F) {
    cv::Mat single = ensureSingleChannelGray(srcNorm32F);
    if (single.type() != CV_32FC1) {
        single.convertTo(single, CV_32FC1);
    }
    cv::Mat cont = single.isContinuous() ? single : single.clone();
    auto img = ItkFloatImage2D::New();
    ItkFloatImage2D::RegionType region;
    ItkFloatImage2D::IndexType start{{0, 0}};
    ItkFloatImage2D::SizeType size{{static_cast<itk::SizeValueType>(cont.cols),
                                    static_cast<itk::SizeValueType>(cont.rows)}};
    region.SetIndex(start);
    region.SetSize(size);
    img->SetRegions(region);
    img->Allocate();
    std::memcpy(img->GetBufferPointer(), cont.ptr<float>(0),
                static_cast<std::size_t>(cont.cols) * static_cast<std::size_t>(cont.rows) * sizeof(float));
    return img;
}

cv::Mat itkFloatToCvMat(const ItkFloatImage2D *img) {
    const auto sz = img->GetLargestPossibleRegion().GetSize();
    const int w = static_cast<int>(sz[0]);
    const int h = static_cast<int>(sz[1]);
    cv::Mat out(h, w, CV_32FC1);
    std::memcpy(out.ptr<float>(0), img->GetBufferPointer(),
                static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * sizeof(float));
    return out;
}

class ItkProgressCancelObserver final : public itk::Command {
public:
    using Self = ItkProgressCancelObserver;
    using Superclass = itk::Command;
    using Pointer = itk::SmartPointer<Self>;
    itkNewMacro(Self);

    const FilterExecutionContext *ctx = nullptr;
    int basePercent = 10;
    int spanPercent = 85;
    int expectedIterations = 0;
    int completedIterations = 0;

    void Execute(itk::Object *caller, const itk::EventObject &event) override {
        Execute(static_cast<const itk::Object *>(caller), event);
    }
    void Execute(const itk::Object *caller, const itk::EventObject &event) override {
        if (!ctx) return;
        if (ctx->isCanceled()) {
            if (auto *proc = const_cast<itk::ProcessObject *>(dynamic_cast<const itk::ProcessObject *>(caller))) {
                proc->SetAbortGenerateData(true);
            }
            if (itk::IterationEvent().CheckEvent(&event) ||
                itk::MultiResolutionIterationEvent().CheckEvent(&event)) {
                throw itk::ProcessAborted(__FILE__, __LINE__);
            }
            return;
        }
        if (itk::ProgressEvent().CheckEvent(&event)) {
            if (const auto *proc = dynamic_cast<const itk::ProcessObject *>(caller)) {
                const int pct = basePercent + static_cast<int>(proc->GetProgress() * spanPercent);
                ctx->reportProgress(std::clamp(pct, 0, 99));
            }
        } else if (itk::IterationEvent().CheckEvent(&event) && expectedIterations > 0) {
            ++completedIterations;
            const double frac = std::clamp(
                static_cast<double>(completedIterations) / static_cast<double>(expectedIterations),
                0.0, 1.0);
            const int pct = basePercent + static_cast<int>(frac * spanPercent);
            ctx->reportProgress(std::clamp(pct, 0, 99));
        }
    }
};
#endif

} // namespace

bool isItkBackendAvailable() noexcept {
#ifdef CT_HAVE_ITK
    return true;
#else
    return false;
#endif
}

void setItkGlobalThreadLimit(int maxThreads) noexcept {
#ifdef CT_HAVE_ITK
    const unsigned int cap = static_cast<unsigned int>(std::max(1, maxThreads));
    itk::MultiThreaderBase::SetGlobalMaximumNumberOfThreads(cap);
    itk::MultiThreaderBase::SetGlobalDefaultNumberOfThreads(cap);
#else
    (void)maxThreads;
#endif
}

// ============================================================================
// ITK Deconvolution Restoration
// ============================================================================

FilterExecutionResult deconvolveImageItk(const cv::Mat &input,
                                         const DeconvolutionOptions &opts,
                                         const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    FilterExecutionResult res;
    res.algorithmId = QStringLiteral("restore.deconv");
    res.algorithmName = QStringLiteral("反卷积复原");
    if (input.empty()) {
        res.errorMessage = QStringLiteral("输入图像为空");
        return res;
    }

#ifndef CT_HAVE_ITK
    (void)opts;
    (void)ctx;
    res.errorMessage = QStringLiteral("ITK 后端不可用（Unavailable）：请确认构建启用 ITK 5.4");
    return res;
#else
    ensureItkFactoriesRegistered();
    QString psfErr;
    cv::Mat psf32 = buildPsfKernel32F(opts, &psfErr);
    if (psf32.empty()) {
        res.errorMessage = psfErr.isEmpty() ? QStringLiteral("构建 PSF 核失败") : psfErr;
        return res;
    }

    const cv::Mat monoIn = ensureSingleChannelGray(input);
    const double maxVal = dynamicRangeMax(monoIn);
    cv::Mat f32;
    monoIn.convertTo(f32, CV_32F, 1.0 / maxVal);
    cv::patchNaNs(f32, 0.0);
    // Avoid strict zeros in Richardson-Lucy multiplicative updates
    if (opts.method == DeconvMethod::RichardsonLucy) {
        cv::max(f32, 1e-4f, f32);
    }
    ctx.reportProgress(10);

    try {
        auto itkIn = cvMatToItkFloat(f32);
        auto itkPsf = cvMatToItkFloat(psf32);
        auto obs = ItkProgressCancelObserver::New();
        obs->ctx = &ctx;

        cv::Mat out32;
        if (opts.method == DeconvMethod::Wiener) {
            using FilterType = itk::WienerDeconvolutionImageFilter<ItkFloatImage2D>;
            auto filter = FilterType::New();
            filter->SetInput(itkIn);
            filter->SetKernelImage(itkPsf);
            filter->SetNormalize(true);
            filter->SetNoiseVariance(std::clamp(opts.noiseVariance, 1e-6, 1.0));
            filter->AddObserver(itk::ProgressEvent(), obs);
            filter->Update();
            out32 = itkFloatToCvMat(filter->GetOutput());
        } else if (opts.method == DeconvMethod::Tikhonov) {
            using FilterType = itk::TikhonovDeconvolutionImageFilter<ItkFloatImage2D>;
            auto filter = FilterType::New();
            filter->SetInput(itkIn);
            filter->SetKernelImage(itkPsf);
            filter->SetNormalize(true);
            filter->SetRegularizationConstant(std::clamp(opts.tikhonovLambda, 1e-6, 1.0));
            filter->AddObserver(itk::ProgressEvent(), obs);
            filter->Update();
            out32 = itkFloatToCvMat(filter->GetOutput());
        } else {
            using FilterType = itk::RichardsonLucyDeconvolutionImageFilter<ItkFloatImage2D>;
            auto filter = FilterType::New();
            filter->SetInput(itkIn);
            filter->SetKernelImage(itkPsf);
            filter->SetNormalize(true);
            filter->SetNumberOfIterations(std::clamp(opts.rlIterations, 1, 60));
            filter->AddObserver(itk::ProgressEvent(), obs);
            filter->Update();
            out32 = itkFloatToCvMat(filter->GetOutput());
        }

        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        cv::threshold(out32, out32, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(out32, out32, 1.0, 1.0, cv::THRESH_TRUNC);
        out32.convertTo(res.outputMat, input.depth(), maxVal);
        if (!ctx.skipQImageCopy) {
            res.outputImage = cvMatToQImageCopy(res.outputMat);
        }
        res.elapsedMs = elapsedMsSince(t0);
        res.sigmaBefore = estimateNoiseSigma(input);
        res.sigmaAfter = estimateNoiseSigma(res.outputMat);
        res.ok = !res.outputMat.empty();
        const QString mName = opts.method == DeconvMethod::Wiener
                                  ? QStringLiteral("ITK Wiener")
                                  : (opts.method == DeconvMethod::Tikhonov
                                         ? QStringLiteral("ITK Tikhonov")
                                         : QStringLiteral("ITK Richardson-Lucy"));
        res.summary = QStringLiteral("%1 反卷积 · %2 ms").arg(mName).arg(res.elapsedMs, 0, 'f', 1);
        ctx.reportProgress(100);
        return res;
    } catch (const itk::ProcessAborted &) {
        res.canceled = true;
        res.errorMessage = QStringLiteral("操作已取消");
        return res;
    } catch (const std::exception &e) {
        res.errorMessage = QStringLiteral("ITK 反卷积异常：%1").arg(QString::fromUtf8(e.what()));
        return res;
    }
#endif
}

// ============================================================================
// ITK v4 2D Image Registration
// ============================================================================

RegistrationResult registerImagesItk(const cv::Mat &fixed,
                                     const cv::Mat &moving,
                                     const RegistrationOptions &opts,
                                     const FilterExecutionContext &ctx) {
    const auto t0 = Clock::now();
    RegistrationResult res;
    if (fixed.empty() || moving.empty()) {
        res.errorMessage = QStringLiteral("基准图像或待配准图像为空");
        return res;
    }

#ifndef CT_HAVE_ITK
    (void)opts;
    (void)ctx;
    res.errorMessage = QStringLiteral("ITK 后端不可用（Unavailable）：请确认构建启用 ITK 5.4");
    return res;
#else
    ensureItkFactoriesRegistered();
    if (ctx.isCanceled()) {
        res.canceled = true;
        res.errorMessage = QStringLiteral("操作已取消");
        return res;
    }
    const cv::Mat fixedMono = ensureSingleChannelGray(fixed);
    const cv::Mat movingMono = ensureSingleChannelGray(moving);
    const double maxF = dynamicRangeMax(fixedMono);
    const double maxM = dynamicRangeMax(movingMono);
    cv::Mat fix32, mov32;
    fixedMono.convertTo(fix32, CV_32F, 1.0 / maxF);
    movingMono.convertTo(mov32, CV_32F, 1.0 / maxM);
    cv::patchNaNs(fix32, 0.0);
    cv::patchNaNs(mov32, 0.0);
    // Estimate moving-image border background so shifted/rotated borders don't introduce harsh 0-valued wedges
    float borderFillVal = 0.0f;
    {
        std::vector<float> borderSamples;
        borderSamples.reserve(static_cast<std::size_t>(mov32.cols * 2 + mov32.rows * 2));
        for (int x = 0; x < mov32.cols; ++x) {
            borderSamples.push_back(mov32.at<float>(0, x));
            borderSamples.push_back(mov32.at<float>(mov32.rows - 1, x));
        }
        for (int y = 0; y < mov32.rows; ++y) {
            borderSamples.push_back(mov32.at<float>(y, 0));
            borderSamples.push_back(mov32.at<float>(y, mov32.cols - 1));
        }
        if (!borderSamples.empty()) {
            const std::size_t mid = borderSamples.size() / 2;
            std::nth_element(borderSamples.begin(), borderSamples.begin() + static_cast<std::ptrdiff_t>(mid),
                             borderSamples.end());
            borderFillVal = borderSamples[mid];
        }
    }
    ctx.reportProgress(10);

    try {
        auto itkFixed = cvMatToItkFloat(fix32);
        auto itkMoving = cvMatToItkFloat(mov32);

        const int levels = std::clamp(opts.pyramidLevels, 1, 4);
        const int maxIters = std::clamp(opts.maxIterations, 10, 500);
        const double samplePct = std::clamp(opts.samplingPercentage, 0.05, 1.0);
        const int bins = std::clamp(opts.histogramBins, 12, 128);

        using ImageMetricBase = itk::ImageToImageMetricv4<ItkFloatImage2D, ItkFloatImage2D>;
        auto configureMetric = [&](auto &reg) -> ImageMetricBase::Pointer {
            ImageMetricBase::Pointer baseMetric;
            if (opts.metric == RegistrationMetricKind::MeanSquares) {
                using MetricType = itk::MeanSquaresImageToImageMetricv4<ItkFloatImage2D, ItkFloatImage2D>;
                auto metric = MetricType::New();
                reg->SetMetric(metric);
                baseMetric = metric;
            } else {
                using MetricType = itk::MattesMutualInformationImageToImageMetricv4<ItkFloatImage2D, ItkFloatImage2D>;
                auto metric = MetricType::New();
                metric->SetNumberOfHistogramBins(static_cast<unsigned int>(bins));
                metric->SetUseMovingImageGradientFilter(false);
                metric->SetUseFixedImageGradientFilter(false);
                reg->SetMetric(metric);
                baseMetric = metric;
            }
            reg->SetMetricSamplingStrategy(std::decay_t<decltype(*reg)>::MetricSamplingStrategyEnum::REGULAR);
            reg->SetMetricSamplingPercentage(samplePct);
            reg->MetricSamplingReinitializeSeed(42);
            return baseMetric;
        };

        auto configurePyramids = [&](auto &reg) {
            typename std::decay_t<decltype(*reg)>::ShrinkFactorsArrayType shrink(static_cast<unsigned int>(levels));
            typename std::decay_t<decltype(*reg)>::SmoothingSigmasArrayType sigmas(static_cast<unsigned int>(levels));
            for (int l = 0; l < levels; ++l) {
                const int factor = 1 << (levels - 1 - l);
                shrink[static_cast<unsigned int>(l)] = static_cast<unsigned int>(factor);
                sigmas[static_cast<unsigned int>(l)] = (factor > 1) ? static_cast<double>(factor) * 0.8 : 0.0;
            }
            reg->SetNumberOfLevels(static_cast<unsigned int>(levels));
            reg->SetShrinkFactorsPerLevel(shrink);
            reg->SetSmoothingSigmasPerLevel(sigmas);
            reg->SmoothingSigmasAreSpecifiedInPhysicalUnitsOff();
        };

        auto resampleWith = [&](const itk::Transform<double, 2, 2> *tf) -> cv::Mat {
            if (ctx.isCanceled()) {
                throw itk::ProcessAborted(__FILE__, __LINE__);
            }
            using ResampleType = itk::ResampleImageFilter<ItkFloatImage2D, ItkFloatImage2D>;
            auto resampler = ResampleType::New();
            resampler->SetInput(itkMoving);
            resampler->SetTransform(tf);
            resampler->UseReferenceImageOn();
            resampler->SetReferenceImage(itkFixed);
            resampler->SetDefaultPixelValue(borderFillVal);
            auto interp = itk::LinearInterpolateImageFunction<ItkFloatImage2D, double>::New();
            resampler->SetInterpolator(interp);
            auto resObs = ItkProgressCancelObserver::New();
            resObs->ctx = &ctx;
            resObs->basePercent = 85;
            resObs->spanPercent = 14;
            resampler->AddObserver(itk::ProgressEvent(), resObs);
            resampler->Update();
            return itkFloatToCvMat(resampler->GetOutput());
        };

        auto attachCancelObservers = [&](auto &reg, auto &optimizer, int totalExpectedIters) {
            auto obs = ItkProgressCancelObserver::New();
            obs->ctx = &ctx;
            obs->basePercent = 12;
            obs->spanPercent = 72;
            obs->expectedIterations = std::max(1, totalExpectedIters);
            optimizer->AddObserver(itk::IterationEvent(), obs);
            reg->AddObserver(itk::IterationEvent(), obs);
            reg->AddObserver(itk::MultiResolutionIterationEvent(), obs);
            reg->AddObserver(itk::ProgressEvent(), obs);
        };

        cv::Mat aligned32;

        if (ctx.isCanceled()) {
            throw itk::ProcessAborted(__FILE__, __LINE__);
        }

        if (opts.transform == RegistrationTransformKind::Translation) {
            using TransformType = itk::TranslationTransform<double, 2>;
            using RegType = itk::ImageRegistrationMethodv4<ItkFloatImage2D, ItkFloatImage2D, TransformType>;
            auto reg = RegType::New();
            auto optimizer = itk::RegularStepGradientDescentOptimizerv4<double>::New();
            optimizer->SetLearningRate(2.0);
            optimizer->SetMinimumStepLength(1e-3);
            optimizer->SetRelaxationFactor(0.5);
            optimizer->SetNumberOfIterations(static_cast<unsigned int>(maxIters));
            reg->SetFixedImage(itkFixed);
            reg->SetMovingImage(itkMoving);
            reg->SetOptimizer(optimizer);
            configureMetric(reg);
            configurePyramids(reg);
            attachCancelObservers(reg, optimizer, maxIters * levels);
            reg->Update();
            const auto *tf = reg->GetTransform();
            const auto off = tf->GetOffset();
            res.shiftX = -off[0];
            res.shiftY = -off[1];
            res.finalMetricValue = optimizer->GetValue();
            res.transformSummary = QStringLiteral("平移 Δx=%1 px, Δy=%2 px")
                                       .arg(res.shiftX, 0, 'f', 2)
                                       .arg(res.shiftY, 0, 'f', 2);
            ctx.reportProgress(85);
            aligned32 = resampleWith(tf);
        } else if (opts.transform == RegistrationTransformKind::RigidEuler2D) {
            using TransformType = itk::Euler2DTransform<double>;
            using RegType = itk::ImageRegistrationMethodv4<ItkFloatImage2D, ItkFloatImage2D, TransformType>;
            auto reg = RegType::New();
            auto initTf = TransformType::New();
            using InitType = itk::CenteredTransformInitializer<TransformType, ItkFloatImage2D, ItkFloatImage2D>;
            auto initializer = InitType::New();
            initializer->SetTransform(initTf);
            initializer->SetFixedImage(itkFixed);
            initializer->SetMovingImage(itkMoving);
            initializer->GeometryOn();
            initializer->InitializeTransform();

            auto optimizer = itk::RegularStepGradientDescentOptimizerv4<double>::New();
            optimizer->SetLearningRate(1.5);
            optimizer->SetMinimumStepLength(1e-3);
            optimizer->SetRelaxationFactor(0.5);
            optimizer->SetNumberOfIterations(static_cast<unsigned int>(maxIters));

            reg->SetFixedImage(itkFixed);
            reg->SetMovingImage(itkMoving);
            reg->SetInitialTransform(initTf);
            reg->InPlaceOn();
            reg->SetOptimizer(optimizer);
            auto metricPtr = configureMetric(reg);
            auto scalesEst = itk::RegistrationParameterScalesFromPhysicalShift<ImageMetricBase>::New();
            scalesEst->SetMetric(metricPtr);
            scalesEst->SetTransformForward(true);
            optimizer->SetScalesEstimator(scalesEst);
            configurePyramids(reg);
            attachCancelObservers(reg, optimizer, maxIters * levels);
            reg->Update();

            const auto *tf = reg->GetTransform();
            res.rotationDeg = -tf->GetAngle() * 180.0 / 3.14159265358979323846;
            const auto tr = tf->GetTranslation();
            res.shiftX = -tr[0];
            res.shiftY = -tr[1];
            res.finalMetricValue = optimizer->GetValue();
            res.transformSummary = QStringLiteral("刚体 Δx=%1 px, Δy=%2 px, θ=%3°")
                                       .arg(res.shiftX, 0, 'f', 2)
                                       .arg(res.shiftY, 0, 'f', 2)
                                       .arg(res.rotationDeg, 0, 'f', 2);
            ctx.reportProgress(85);
            aligned32 = resampleWith(tf);
        } else if (opts.transform == RegistrationTransformKind::Affine) {
            using TransformType = itk::AffineTransform<double, 2>;
            using RegType = itk::ImageRegistrationMethodv4<ItkFloatImage2D, ItkFloatImage2D, TransformType>;
            auto reg = RegType::New();
            auto initTf = TransformType::New();
            using InitType = itk::CenteredTransformInitializer<TransformType, ItkFloatImage2D, ItkFloatImage2D>;
            auto initializer = InitType::New();
            initializer->SetTransform(initTf);
            initializer->SetFixedImage(itkFixed);
            initializer->SetMovingImage(itkMoving);
            initializer->GeometryOn();
            initializer->InitializeTransform();

            auto optimizer = itk::RegularStepGradientDescentOptimizerv4<double>::New();
            optimizer->SetLearningRate(1.0);
            optimizer->SetMinimumStepLength(1e-4);
            optimizer->SetRelaxationFactor(0.5);
            optimizer->SetNumberOfIterations(static_cast<unsigned int>(maxIters));

            reg->SetFixedImage(itkFixed);
            reg->SetMovingImage(itkMoving);
            reg->SetInitialTransform(initTf);
            reg->InPlaceOn();
            reg->SetOptimizer(optimizer);
            auto metricPtr = configureMetric(reg);
            auto scalesEst = itk::RegistrationParameterScalesFromPhysicalShift<ImageMetricBase>::New();
            scalesEst->SetMetric(metricPtr);
            scalesEst->SetTransformForward(true);
            optimizer->SetScalesEstimator(scalesEst);
            configurePyramids(reg);
            attachCancelObservers(reg, optimizer, maxIters * levels);
            reg->Update();

            const auto *tf = reg->GetTransform();
            const auto tr = tf->GetTranslation();
            const auto mat = tf->GetMatrix();
            res.shiftX = -tr[0];
            res.shiftY = -tr[1];
            res.rotationDeg = -std::atan2(mat(1, 0), mat(0, 0)) * 180.0 / 3.14159265358979323846;
            res.finalMetricValue = optimizer->GetValue();
            res.transformSummary = QStringLiteral("仿射 Δx=%1 px, Δy=%2 px, θ=%3°")
                                       .arg(res.shiftX, 0, 'f', 2)
                                       .arg(res.shiftY, 0, 'f', 2)
                                       .arg(res.rotationDeg, 0, 'f', 2);
            ctx.reportProgress(85);
            aligned32 = resampleWith(tf);
        } else {
            // B-Spline deformable registration (ITK LBFGSBOptimizerv4)
            using TransformType = itk::BSplineTransform<double, 2, 3>;
            using RegType = itk::ImageRegistrationMethodv4<ItkFloatImage2D, ItkFloatImage2D, TransformType>;
            auto reg = RegType::New();
            auto initTf = TransformType::New();
            using InitType = itk::BSplineTransformInitializer<TransformType, ItkFloatImage2D>;
            auto initializer = InitType::New();
            const unsigned int meshNodes = static_cast<unsigned int>(std::clamp(opts.bsplineGridNodes, 3, 16));
            TransformType::MeshSizeType meshSize;
            meshSize.Fill(meshNodes);
            initializer->SetTransform(initTf);
            initializer->SetImage(itkFixed);
            initializer->SetTransformDomainMeshSize(meshSize);
            initializer->InitializeTransform();

            auto optimizer = itk::LBFGSBOptimizerv4::New();
            optimizer->SetGradientConvergenceTolerance(1e-5);
            optimizer->SetNumberOfIterations(static_cast<unsigned int>(maxIters));
            optimizer->SetMaximumNumberOfFunctionEvaluations(static_cast<unsigned int>(maxIters * 2));
            optimizer->SetMaximumNumberOfCorrections(7);

            reg->SetFixedImage(itkFixed);
            reg->SetMovingImage(itkMoving);
            reg->SetInitialTransform(initTf);
            reg->InPlaceOn();
            reg->SetOptimizer(optimizer);
            configureMetric(reg);
            // Single-level B-Spline on fixed mesh domain for stability
            RegType::ShrinkFactorsArrayType shrink(1);
            RegType::SmoothingSigmasArrayType sigmas(1);
            shrink[0] = 1;
            sigmas[0] = 0.0;
            reg->SetNumberOfLevels(1);
            reg->SetShrinkFactorsPerLevel(shrink);
            reg->SetSmoothingSigmasPerLevel(sigmas);
            attachCancelObservers(reg, optimizer, maxIters);
            reg->Update();

            const auto *tf = reg->GetTransform();
            res.finalMetricValue = optimizer->GetValue();
            res.transformSummary = QStringLiteral("B-Spline 弹性配准（%1×%1 网格）").arg(meshNodes);
            ctx.reportProgress(85);
            aligned32 = resampleWith(tf);
        }

        if (ctx.isCanceled()) {
            res.canceled = true;
            res.errorMessage = QStringLiteral("操作已取消");
            return res;
        }
        cv::threshold(aligned32, aligned32, 0.0, 0.0, cv::THRESH_TOZERO);
        cv::threshold(aligned32, aligned32, 1.0, 1.0, cv::THRESH_TRUNC);
        aligned32.convertTo(res.alignedMat, movingMono.depth(), maxM);
        res.alignedImage = cvMatToQImageCopy(res.alignedMat);
        res.elapsedMs = elapsedMsSince(t0);
        res.ok = !res.alignedMat.empty();
        res.summary = QStringLiteral("ITK 配准完成 · %1 · Metric=%2 · %3 ms")
                          .arg(res.transformSummary)
                          .arg(res.finalMetricValue, 0, 'f', 4)
                          .arg(res.elapsedMs, 0, 'f', 1);
        ctx.reportProgress(100);
        return res;
    } catch (const itk::ProcessAborted &) {
        res.canceled = true;
        res.errorMessage = QStringLiteral("操作已取消");
        return res;
    } catch (const std::exception &e) {
        res.errorMessage = QStringLiteral("ITK 配准异常：%1").arg(QString::fromUtf8(e.what()));
        return res;
    }
#endif
}

QImage buildRegistrationComparison(const cv::Mat &fixed,
                                   const cv::Mat &aligned,
                                   RegistrationComparisonKind kind,
                                   int checkerCells) {
    if (fixed.empty() || aligned.empty()) return {};
    cv::Mat al = aligned;
    if (al.size() != fixed.size()) {
        cv::resize(aligned, al, fixed.size(), 0, 0, cv::INTER_LINEAR);
    }
    const double maxF = dynamicRangeMax(fixed);
    const double maxA = dynamicRangeMax(al);

    if (kind == RegistrationComparisonKind::AlignedMoving) {
        return cvMatToQImageCopy(al);
    }
    if (kind == RegistrationComparisonKind::AbsoluteDifference) {
        cv::Mat f32, a32, diff, dst;
        fixed.convertTo(f32, CV_32F, 1.0 / maxF);
        al.convertTo(a32, CV_32F, 1.0 / maxA);
        diff = cv::abs(f32 - a32);
        diff.convertTo(dst, fixed.depth(), maxF);
        return cvMatToQImageCopy(dst);
    }
    if (kind == RegistrationComparisonKind::Checkerboard) {
        cv::Mat f8, a8;
        fixed.convertTo(f8, CV_8U, 255.0 / maxF);
        al.convertTo(a8, CV_8U, 255.0 / maxA);
        const int cells = std::clamp(checkerCells, 2, 32);
        const int cw = std::max(1, f8.cols / cells);
        const int ch = std::max(1, f8.rows / cells);
        cv::Mat out(f8.size(), CV_8UC1);
        for (int y = 0; y < f8.rows; ++y) {
            const int cy = y / ch;
            const auto *fr = f8.ptr<std::uint8_t>(y);
            const auto *ar = a8.ptr<std::uint8_t>(y);
            auto *orow = out.ptr<std::uint8_t>(y);
            for (int x = 0; x < f8.cols; ++x) {
                const int cx = x / cw;
                orow[x] = (((cx + cy) & 1) == 0) ? fr[x] : ar[x];
            }
        }
        return cvMatToQImageCopy(out);
    }

    // Red-Cyan overlay: Fixed -> Red channel, Aligned -> Green+Blue (Cyan) channels
    cv::Mat f8, a8;
    fixed.convertTo(f8, CV_8U, 255.0 / maxF);
    al.convertTo(a8, CV_8U, 255.0 / maxA);
    QImage rgb(f8.cols, f8.rows, QImage::Format_RGB888);
    for (int y = 0; y < f8.rows; ++y) {
        const auto *fr = f8.ptr<std::uint8_t>(y);
        const auto *ar = a8.ptr<std::uint8_t>(y);
        auto *dst = rgb.scanLine(y);
        for (int x = 0; x < f8.cols; ++x) {
            dst[x * 3 + 0] = fr[x];
            dst[x * 3 + 1] = ar[x];
            dst[x * 3 + 2] = ar[x];
        }
    }
    return rgb;
}

// ============================================================================
// Registered ITK Deconvolution Algorithm for ImageFilterRegistry & Recipes
// ============================================================================

namespace {

class ItkDeconvolutionAlgo final : public IImageFilterAlgorithm {
public:
    QString id() const override { return QStringLiteral("restore.deconv"); }
    QString displayName() const override { return QStringLiteral("反卷积复原"); }
    QString ribbonPage() const override { return QStringLiteral("高级复原与融合"); }
    QString ribbonGroup() const override { return QStringLiteral("复原与多图融合"); }
    QString iconName() const override { return QStringLiteral("flash"); }
    bool isInputReadOnly() const noexcept override { return true; }
    QString description() const override {
        return QStringLiteral("基于 ITK 5.4 的工业 16-bit 反卷积复原（Richardson-Lucy / Wiener / Tikhonov），支持焦点高斯、运动模糊、圆盘散焦与外部 PSF。");
    }
    std::vector<ParameterDescriptor> parameterSchema() const override {
        return {
            {QStringLiteral("method"), QStringLiteral("反卷积算法"),
             QStringLiteral("Richardson-Lucy 适合泊松/量子噪声；Wiener 与 Tikhonov 频域一步复原速度快"),
             ParameterKind::Enum, QStringLiteral("rl"), 0, 2, 1, 0, {},
             {QStringLiteral("Richardson-Lucy 迭代（ITK）"), QStringLiteral("Wiener 维纳反卷积（ITK）"),
              QStringLiteral("Tikhonov 正则反卷积（ITK）")},
             {QStringLiteral("rl"), QStringLiteral("wiener"), QStringLiteral("tikhonov")}},
            {QStringLiteral("psfKind"), QStringLiteral("PSF 模糊核模型"),
             QStringLiteral("选择物理点扩散函数模型或加载外部标定 PSF 图"),
             ParameterKind::Enum, QStringLiteral("gaussian"), 0, 3, 1, 0, {},
             {QStringLiteral("高斯焦点模糊"), QStringLiteral("线性运动模糊"),
              QStringLiteral("圆盘散焦模糊"), QStringLiteral("外部 PSF 图像")},
             {QStringLiteral("gaussian"), QStringLiteral("motion"),
              QStringLiteral("disk"), QStringLiteral("external")}},
            {QStringLiteral("psfSigma"), QStringLiteral("高斯核 σ"),
             QStringLiteral("高斯焦点模糊标准差"),
             ParameterKind::Double, 1.6, 0.4, 15.0, 0.2, 2, QStringLiteral("px"), {}, {}},
            {QStringLiteral("motionLength"), QStringLiteral("运动模糊长度"),
             QStringLiteral("线性运动模糊像素长度"),
             ParameterKind::Double, 9.0, 3.0, 61.0, 1.0, 1, QStringLiteral("px"), {}, {}},
            {QStringLiteral("motionAngleDeg"), QStringLiteral("运动模糊角度"),
             QStringLiteral("运动方向角度（°）"),
             ParameterKind::Double, 0.0, -180.0, 180.0, 5.0, 1, QStringLiteral("°"), {}, {}},
            {QStringLiteral("diskRadius"), QStringLiteral("圆盘散焦半径"),
             QStringLiteral("散焦圆盘半径"),
             ParameterKind::Double, 3.0, 1.0, 25.0, 0.5, 1, QStringLiteral("px"), {}, {}},
            {QStringLiteral("rlIterations"), QStringLiteral("RL 迭代次数"),
             QStringLiteral("仅 Richardson-Lucy 模式有效"),
             ParameterKind::Int, 12, 1, 50, 1, 0, QStringLiteral("次"), {}, {}},
            {QStringLiteral("noiseVariance"), QStringLiteral("噪声方差 / 正则系数"),
             QStringLiteral("Wiener 噪声方差或 Tikhonov 正则化 λ"),
             ParameterKind::Double, 0.005, 0.0001, 0.50, 0.002, 4, {}, {}, {}},
            {QStringLiteral("externalPsfPath"), QStringLiteral("外部 PSF 图像"),
             QStringLiteral("仅“外部 PSF 图像”模式有效"),
             ParameterKind::FilePath, QString(), 0, 0, 0, 0, {}, {}, {}}
        };
    }
    FilterExecutionResult execute(const cv::Mat &input,
                                  const FilterParameterMap &params,
                                  const FilterExecutionContext &ctx) const override {
        DeconvolutionOptions opts;
        const QString m = params.value(QStringLiteral("method"), QStringLiteral("rl")).toString();
        if (m == QStringLiteral("wiener")) opts.method = DeconvMethod::Wiener;
        else if (m == QStringLiteral("tikhonov")) opts.method = DeconvMethod::Tikhonov;
        else opts.method = DeconvMethod::RichardsonLucy;

        const QString pk = params.value(QStringLiteral("psfKind"), QStringLiteral("gaussian")).toString();
        if (pk == QStringLiteral("motion")) opts.psfKind = PsfKind::LinearMotion;
        else if (pk == QStringLiteral("disk")) opts.psfKind = PsfKind::DiskDefocus;
        else if (pk == QStringLiteral("external")) opts.psfKind = PsfKind::ExternalImage;
        else opts.psfKind = PsfKind::GaussianFocalSpot;

        opts.psfSigma = params.value(QStringLiteral("psfSigma"), 1.6).toDouble();
        opts.motionLength = params.value(QStringLiteral("motionLength"), 9.0).toDouble();
        opts.motionAngleDeg = params.value(QStringLiteral("motionAngleDeg"), 0.0).toDouble();
        opts.diskRadius = params.value(QStringLiteral("diskRadius"), 3.0).toDouble();
        opts.rlIterations = params.value(QStringLiteral("rlIterations"), 12).toInt();
        opts.noiseVariance = params.value(QStringLiteral("noiseVariance"), 0.005).toDouble();
        opts.tikhonovLambda = opts.noiseVariance;
        opts.externalPsfPath = params.value(QStringLiteral("externalPsfPath")).toString();
        return deconvolveImageItk(input, opts, ctx);
    }
};

} // namespace

void registerBuiltinItkAlgorithms(ImageFilterRegistry &registry) {
    registry.registerAlgorithm(std::make_shared<ItkDeconvolutionAlgo>());
}

} // namespace ct::proc
