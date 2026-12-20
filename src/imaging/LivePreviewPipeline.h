#pragma once
#include "acquisition/DetectorImage.h"

// Dedicated serial off-UI live preview processing pipeline (ct_image_pipeline).
//
// Guarantees:
// - Bounded input slot: at most 1 in-flight frame + 1 latest pending frame.
//   Newer arrivals replace the pending slot (incrementing droppedCount) and
//   NEVER cancel an in-flight frame so slower CPUs never suffer continuous starvation.
// - Stateful operators (LiveSlidingAverageFilter, TemporalRecursiveFilter) run
//   strictly in arrival order on the stream's single serial worker thread and
//   auto-reset whenever pairId, runId, epoch, image size, validBits, or
//   calibration/filter configuration changes.
// - Calibration maps are read through immutable versioned CalibrationSnapshot
//   (ZERO per-frame cloning!).
// - Output LivePresentedPacket bundles rawBuffer, processedBuffer, stats,
//   8-bit displayImage, recomputed measurements, and frame identity atomically
//   for 100% same-frame consistency.
// - Strictly Qt6::Core / Qt6::Gui / OpenCV only — NO QWidget, ADS, or SDK headers!

#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "imaging/ImageProcessingRuntime.h"
#include "processing/CalibrationAlgorithms.h"
#include "processing/ImageFilterFramework.h"
#include "processing/MetrologyFramework.h"

#include <QImage>
#include <QObject>
#include <QPointer>
#include <QString>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

namespace ct::imaging {

struct LivePreviewInput {
    ImageBuffer rawBuffer; // Zero-copy external owner (PreviewImagePacket pixels)
    LiveFrameIdentity identity;
    QString streamTitle;
    QString streamMeta;
    std::int64_t receivedMonotonicMs = 0;
    acq::DetectorImageMap imageMap;
    std::shared_ptr<const std::vector<std::uint16_t>> previewSource;
};

struct LivePreviewConfig {
    proc::LiveCalibrationOptions calibOpts{};
    proc::CalibrationSnapshot calibSnapshot{};
    bool slidingAverageEnabled = false;
    int slidingAverageWindow = 4;
    bool recursiveEnabled = false;
    proc::TemporalRecursiveFilter::Options recursiveOpts{};

    DisplayMappingParams displayParams{};
    bool autoWindowInitialized = false;
    bool compareRaw = false;

    std::vector<proc::MeasurementItem> measurements;
    proc::EdgeDetectOptions edgeOptions{};
    std::uint64_t cnrReferenceId = 0;

    std::uint64_t configVersion = 1;
    std::uint64_t displayMappingVersion = 1;
    std::uint64_t metrologyVersion = 1;
};

struct LivePresentedPacket {
    LiveFrameBundle bundle;
    CachedBufferStats stats;
    QImage displayImage;
    DisplayMappingParams appliedMapping;
    bool appliedCompareRaw = false;
    bool usedInitialAutoWl = false;
    std::vector<proc::MeasurementItem> measurements;

    std::uint64_t streamGeneration = 0;
    std::uint64_t configVersion = 0;
    std::uint64_t displayMappingVersion = 0;
    std::uint64_t metrologyVersion = 0;
    std::uint64_t processedSequence = 0;
    std::uint64_t totalDroppedCount = 0;
    double processingMs = 0.0;
};

struct LivePipelineStats {
    std::uint64_t submittedFrames = 0;
    std::uint64_t processedFrames = 0;
    std::uint64_t droppedFrames = 0;
    std::uint64_t inputDroppedFrames = 0;
    std::uint64_t outputDroppedFrames = 0;
    std::uint64_t streamGeneration = 0;
    std::uint64_t configVersion = 0;
    std::uint64_t displayMappingVersion = 0;
    std::uint64_t metrologyVersion = 0;
    bool hasPendingOutput = false;
    int slidingAverageCount = 0;
    int recursiveFrameCount = 0;
    double lastProcessingMs = 0.0;
};

class LivePreviewPipeline final : public IManagedPipelineStream,
                                  public std::enable_shared_from_this<LivePreviewPipeline> {
public:
    using PresentCallback = std::function<void(LivePresentedPacket)>;
    // Optional test/benchmark hook injected around frame computation
    using FrameWorkHook = std::function<void(const LivePreviewInput &)>;

    static std::shared_ptr<LivePreviewPipeline> create(
        ImageProcessingRuntime *runtime = nullptr);

    ~LivePreviewPipeline() override;

    LivePreviewPipeline(const LivePreviewPipeline &) = delete;
    LivePreviewPipeline &operator=(const LivePreviewPipeline &) = delete;

    // Bind Qt receiver + UI presentation callback (invoked via Qt::QueuedConnection)
    void setReceiver(QPointer<QObject> receiver, PresentCallback onPresented);
    void detachReceiver();

    // Update preview processing/display/metrology configuration.
    // Returns monotonic configVersion; resets stateful operators ONLY when processing params change.
    std::uint64_t updateConfig(const LivePreviewConfig &config,
                               bool resetStatefulFilters = false);
    // Returns monotonic displayMappingVersion (NEVER resets temporal/sliding filters!).
    std::uint64_t updateDisplayMapping(const DisplayMappingParams &params,
                                       bool compareRaw,
                                       bool autoWindowInitialized = true);
    // Returns monotonic metrologyVersion (NEVER resets temporal/sliding filters!).
    std::uint64_t updateMetrologySnapshot(std::vector<proc::MeasurementItem> measurements,
                                          const proc::EdgeDetectOptions &edgeOptions,
                                          std::uint64_t cnrReferenceId);
    void requestResetSlidingAverage();
    void requestResetRecursiveFilter();

    // Submit a new live frame (zero-copy ImageBuffer).
    // Never blocks UI; replaces pending slot if busy (never cancels in-flight frame).
    void submitFrame(LivePreviewInput input);

    // Optional hook for deterministic concurrency tests (e.g. slow consumer simulation)
    void setTestFrameHook(FrameWorkHook hook);

    LivePipelineStats stats() const;
    std::uint64_t currentConfigVersion() const noexcept;
    std::uint64_t currentDisplayMappingVersion() const noexcept;
    std::uint64_t currentMetrologyVersion() const noexcept;
    std::uint64_t currentStreamGeneration() const noexcept;

    // IManagedPipelineStream
    void requestStopAsync() override;
    bool isWorkerExited() const noexcept override;
    void joinBlocking() override;

private:
    explicit LivePreviewPipeline(ImageProcessingRuntime *runtime);
    void ensureWorkerStartedLocked();
    void workerLoop();

    ImageProcessingRuntime *runtime_ = nullptr;

    mutable std::mutex mutex_;
    std::condition_variable cv_;
    std::thread worker_;
    bool workerStarted_ = false;
    bool stopRequested_ = false;
    std::atomic<bool> workerExited_{true};

    QPointer<QObject> receiver_;
    bool hasReceiver_ = false;
    PresentCallback onPresented_;
    FrameWorkHook testHook_;
    std::atomic<std::uint64_t> receiverEpoch_{0};

    LivePreviewConfig config_;
    std::optional<LivePreviewInput> pending_;
    // Bounded 1-slot latest output mailbox + single coalesced UI notification flag
    std::optional<LivePresentedPacket> latestOutput_;
    bool uiNotificationPending_ = false;

    bool pendingResetSliding_ = false;
    bool pendingResetRecursive_ = false;

    std::atomic<std::uint64_t> streamGeneration_{1};
    std::atomic<std::uint64_t> configVersion_{1};
    std::atomic<std::uint64_t> displayMappingVersion_{1};
    std::atomic<std::uint64_t> metrologyVersion_{1};

    std::uint64_t submittedCount_ = 0;
    std::uint64_t processedCount_ = 0;
    std::uint64_t droppedCount_ = 0;
    std::uint64_t inputDroppedCount_ = 0;
    std::uint64_t outputDroppedCount_ = 0;
    int lastSlidingCount_ = 0;
    int lastRecursiveCount_ = 0;
    double lastProcessingMs_ = 0.0;

    // Worker-thread-exclusive stateful operators (never touched by UI thread!)
    proc::LiveSlidingAverageFilter slidingAvg_{4};
    proc::TemporalRecursiveFilter recursiveFilter_;
    std::string lastRunId_;
    int lastPairId_ = -1;
    std::uint64_t lastEpoch_ = 0;
    QSize lastSize_;
    int lastValidBits_ = 0;
    std::uint64_t lastCalibVersion_ = 0;
    proc::LiveCalibrationOptions lastCalibOpts_{};
    bool lastSlidingEnabled_ = false;
    int lastSlidingWindow_ = 4;
    bool lastRecursiveEnabled_ = false;
    proc::TemporalRecursiveFilter::Options lastRecursiveOpts_{};
};

} // namespace ct::imaging
