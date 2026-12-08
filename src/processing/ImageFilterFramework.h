#pragma once

#include <QImage>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <opencv2/core.hpp>

#include <atomic>
#include <deque>
#include <functional>
#include <memory>
#include <vector>

namespace ct::proc {

enum class ParameterKind {
    Int,
    Double,
    Bool,
    Enum,
    FilePath
};

struct ParameterDescriptor {
    QString key;
    QString label;
    QString tooltip;
    ParameterKind kind = ParameterKind::Double;
    QVariant defaultValue;
    double minValue = 0.0;
    double maxValue = 100.0;
    double step = 1.0;
    int decimals = 2;
    QString unit;
    QStringList enumLabels;
    QStringList enumValues;
};

using FilterParameterMap = QVariantMap;

struct FilterExecutionContext {
    std::atomic<bool> *cancel = nullptr;
    std::function<void(int)> onProgress;
    // When true (e.g. intermediate recipe steps or ImageBuffer pipeline), skip
    // allocating a redundant QImage copy from outputMat.
    bool skipQImageCopy = false;

    bool isCanceled() const noexcept {
        return cancel && cancel->load(std::memory_order_relaxed);
    }
    void reportProgress(int percent) const {
        if (onProgress) onProgress(percent);
    }
};

struct FilterExecutionResult {
    bool ok = false;
    bool canceled = false;
    cv::Mat outputMat;
    QImage outputImage;
    double elapsedMs = 0.0;
    double sigmaBefore = 0.0;
    double sigmaAfter = 0.0;
    QString algorithmId;
    QString algorithmName;
    QString summary;
    QString errorMessage;
};

// Extensible algorithm contract: algorithms implement this interface and register
// with ImageFilterRegistry; the floating parameter UI, presets, multi-step recipes,
// async worker, progress/cancel, and per-window Undo/Redo work automatically.
class IImageFilterAlgorithm {
public:
    virtual ~IImageFilterAlgorithm() = default;

    virtual QString id() const = 0;
    virtual QString displayName() const = 0;
    virtual QString ribbonPage() const { return QStringLiteral("图像增强与校准"); }
    virtual QString ribbonGroup() const = 0;
    virtual QString iconName() const = 0;
    virtual QString description() const = 0;
    virtual bool isTemporalMultiFrame() const { return false; }
    // Algorithms handled by dedicated interactive dialogs (e.g. FFT spectrum,
    // Calibration Studio, Multi-image Registration/Stitching/HDR) can set this
    // false so CtModules opens their specialized dialog rather than the generic
    // parameter form, while still remaining runnable inside multi-step recipes.
    virtual bool exposeInGenericRibbon() const { return true; }
    // Audited built-in algorithms that never mutate input cv::Mat in-place may
    // override this to true so callers can pass zero-copy read-only views.
    virtual bool isInputReadOnly() const noexcept { return false; }

    virtual std::vector<ParameterDescriptor> parameterSchema() const = 0;

    FilterParameterMap defaultParameters() const {
        FilterParameterMap map;
        for (const auto &p : parameterSchema()) {
            map.insert(p.key, p.defaultValue);
        }
        return map;
    }

    virtual FilterExecutionResult execute(
        const cv::Mat &input,
        const FilterParameterMap &params,
        const FilterExecutionContext &ctx) const = 0;
};

inline bool isEnhanceRibbonPage(const QString &page) {
    return page == QStringLiteral("图像增强与校准") || page == QStringLiteral("page.enhance") ||
           page == QStringLiteral("Enhancement / Calibration") ||
           page == QStringLiteral("Image Enhancement & Calibration");
}

inline bool isAdvancedRibbonPage(const QString &page) {
    return page == QStringLiteral("高级复原与融合") || page == QStringLiteral("page.restore") ||
           page == QStringLiteral("Restoration / Fusion") ||
           page == QStringLiteral("Advanced Restoration & Fusion");
}

class ImageFilterRegistry final {
public:
    static ImageFilterRegistry &instance();

    void registerAlgorithm(std::shared_ptr<IImageFilterAlgorithm> algorithm);
    bool unregisterAlgorithm(const QString &id);
    std::vector<std::shared_ptr<IImageFilterAlgorithm>> all() const;
    std::shared_ptr<IImageFilterAlgorithm> find(const QString &id) const;

private:
    ImageFilterRegistry();
    std::vector<std::shared_ptr<IImageFilterAlgorithm>> algorithms_;
};

// Stateful motion-adaptive OpenCV multi-frame temporal recursive filter
// (supports both real-time DR/CT live streams and offline multi-frame stacks).
class TemporalRecursiveFilter final {
public:
    struct Options {
        double alpha = 0.25;              // IIR blend weight (0.05..1.0)
        bool adaptiveMotion = true;       // Suppress ghosting on moving edges
        double motionThresholdNorm = 0.05;// Normalized to image dynamic range
        double motionBoostFactor = 3.0;   // Alpha multiplier when motion detected
    };

    TemporalRecursiveFilter() = default;
    explicit TemporalRecursiveFilter(Options opts) : options_(opts) {}

    void setOptions(Options opts) { options_ = opts; }
    Options options() const noexcept { return options_; }

    void reset();
    int frameCount() const noexcept { return frameCount_; }

    // Processes one Mono8 or Mono16 cv::Mat frame and returns the filtered cv::Mat
    // of the same depth & size. Auto-resets on resolution/depth change.
    cv::Mat pushFrame(const cv::Mat &frame);

    // Batch helper for offline multi-frame stack (files or RunStore chunk frames).
    static FilterExecutionResult processStack(
        const std::vector<cv::Mat> &frames,
        const Options &opts,
        const FilterExecutionContext &ctx = {});

private:
    Options options_;
    cv::Mat accumulator32F_;
    int lastDepth_ = -1;
    int frameCount_ = 0;
};

// Stateful sliding-window / cumulative live frame averager for real-time DR preview
// (does not mutate formal RunStore raw frames; auto-resets on size/depth change).
class LiveSlidingAverageFilter final {
public:
    explicit LiveSlidingAverageFilter(int windowSize = 4);

    void setWindowSize(int windowSize);
    int windowSize() const noexcept { return windowSize_; }
    int currentCount() const noexcept { return static_cast<int>(ring_.size()); }
    void reset();

    cv::Mat pushFrame(const cv::Mat &frame);

private:
    int windowSize_ = 4;
    int lastDepth_ = -1;
    cv::Size lastSize_;
    cv::Mat sum64F_;
    std::deque<cv::Mat> ring_;
};

// Registers built-in algorithm families into ImageFilterRegistry.
void registerBuiltinDenoisingAlgorithms(ImageFilterRegistry &registry);
void registerBuiltinEnhancementAlgorithms(ImageFilterRegistry &registry);
void registerBuiltinCalibrationAlgorithms(ImageFilterRegistry &registry);
void registerBuiltinFrequencyAlgorithms(ImageFilterRegistry &registry);
void registerBuiltinItkAlgorithms(ImageFilterRegistry &registry);

} // namespace ct::proc
