#pragma once

#include <QImage>
#include <QString>
#include <QStringList>
#include <QVariantMap>

#include <opencv2/core.hpp>

#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace ct::proc {

enum class ParameterKind {
    Int,
    Double,
    Bool,
    Enum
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

// Extensible algorithm contract: future algorithms (CLAHE, Sharpen, Unsharp Mask,
// Morphology, Bandpass, etc.) implement this interface and register with
// ImageFilterRegistry; the floating parameter UI, async worker, progress/cancel,
// and per-window Undo/Redo work automatically without modifying UI framework code!
class IImageFilterAlgorithm {
public:
    virtual ~IImageFilterAlgorithm() = default;

    virtual QString id() const = 0;
    virtual QString displayName() const = 0;
    virtual QString ribbonGroup() const = 0;
    virtual QString iconName() const = 0;
    virtual QString description() const = 0;
    virtual bool isTemporalMultiFrame() const { return false; }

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

class ImageFilterRegistry final {
public:
    static ImageFilterRegistry &instance();

    void registerAlgorithm(std::shared_ptr<IImageFilterAlgorithm> algorithm);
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

// Registers all 12 built-in industrial denoising algorithms into ImageFilterRegistry.
void registerBuiltinDenoisingAlgorithms(ImageFilterRegistry &registry);

} // namespace ct::proc
