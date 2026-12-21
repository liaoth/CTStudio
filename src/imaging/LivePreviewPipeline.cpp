#include "imaging/LivePreviewPipeline.h"

#include "Logging.h"

#include <QMetaObject>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <exception>

namespace ct::imaging {
namespace {

bool calibOptsEqual(const proc::LiveCalibrationOptions &a,
                    const proc::LiveCalibrationOptions &b) noexcept {
    return a.enableDark == b.enableDark &&
           a.enableFlat == b.enableFlat &&
           a.enableDefect == b.enableDefect &&
           a.defectRepairMode == b.defectRepairMode;
}

bool recursiveOptsEqual(const proc::TemporalRecursiveFilter::Options &a,
                        const proc::TemporalRecursiveFilter::Options &b) noexcept {
    return std::abs(a.alpha - b.alpha) < 1e-9 &&
           a.adaptiveMotion == b.adaptiveMotion &&
           std::abs(a.motionThresholdNorm - b.motionThresholdNorm) < 1e-9 &&
           std::abs(a.motionBoostFactor - b.motionBoostFactor) < 1e-9;
}

} // namespace

std::shared_ptr<LivePreviewPipeline> LivePreviewPipeline::create(
    ImageProcessingRuntime *runtime) {
    auto ptr = std::shared_ptr<LivePreviewPipeline>(new LivePreviewPipeline(runtime));
    if (runtime) {
        runtime->registerManagedStream(ptr);
    }
    return ptr;
}

LivePreviewPipeline::LivePreviewPipeline(ImageProcessingRuntime *runtime)
    : runtime_(runtime) {
    ImageProcessingRuntime::configureGlobalOperatorThreadCapOnce();
}

LivePreviewPipeline::~LivePreviewPipeline() {
    requestStopAsync();
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (worker_.joinable()) {
            toJoin = std::move(worker_);
        }
    }
    if (toJoin.joinable()) {
        if (toJoin.get_id() == std::this_thread::get_id()) {
            toJoin.detach();
        } else {
            toJoin.join();
        }
    }
}

void LivePreviewPipeline::setReceiver(QPointer<QObject> receiver, PresentCallback onPresented) {
    std::lock_guard<std::mutex> lock(mutex_);
    receiverEpoch_.fetch_add(1, std::memory_order_acq_rel);
    latestOutput_.reset();
    uiNotificationPending_ = false;
    receiver_ = receiver;
    hasReceiver_ = !receiver.isNull();
    onPresented_ = std::move(onPresented);
}

void LivePreviewPipeline::detachReceiver() {
    std::lock_guard<std::mutex> lock(mutex_);
    receiverEpoch_.fetch_add(1, std::memory_order_acq_rel);
    latestOutput_.reset();
    uiNotificationPending_ = false;
    receiver_.clear();
    hasReceiver_ = false;
    onPresented_ = {};
}

std::uint64_t LivePreviewPipeline::updateConfig(const LivePreviewConfig &config,
                                                bool resetStatefulFilters) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool processingChanged =
        resetStatefulFilters ||
        !calibOptsEqual(config_.calibOpts, config.calibOpts) ||
        config_.calibSnapshot.version != config.calibSnapshot.version ||
        config_.slidingAverageEnabled != config.slidingAverageEnabled ||
        config_.slidingAverageWindow != config.slidingAverageWindow ||
        config_.recursiveEnabled != config.recursiveEnabled ||
        !recursiveOptsEqual(config_.recursiveOpts, config.recursiveOpts);
    const bool mappingChanged =
        (config_.displayParams != config.displayParams) ||
        (config_.compareRaw != config.compareRaw) ||
        (config_.autoWindowInitialized != config.autoWindowInitialized);
    const bool metrologyChanged =
        (config_.cnrReferenceId != config.cnrReferenceId) ||
        (config_.measurements.size() != config.measurements.size()) ||
        (config_.edgeOptions.enabled != config.edgeOptions.enabled) ||
        (config_.edgeOptions.mode != config.edgeOptions.mode) ||
        (config_.edgeOptions.bandWidthPx != config.edgeOptions.bandWidthPx);

    config_ = config;
    std::uint64_t ver = configVersion_.load(std::memory_order_acquire);
    if (processingChanged) {
        ver = configVersion_.fetch_add(1, std::memory_order_acq_rel) + 1;
        pendingResetSliding_ = true;
        pendingResetRecursive_ = true;
    }
    std::uint64_t mapVer = displayMappingVersion_.load(std::memory_order_acquire);
    if (mappingChanged) {
        mapVer = displayMappingVersion_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    std::uint64_t metVer = metrologyVersion_.load(std::memory_order_acquire);
    if (metrologyChanged) {
        metVer = metrologyVersion_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    config_.configVersion = ver;
    config_.displayMappingVersion = mapVer;
    config_.metrologyVersion = metVer;
    return ver;
}

std::uint64_t LivePreviewPipeline::updateDisplayMapping(const DisplayMappingParams &params,
                                                        bool compareRaw,
                                                        bool autoWindowInitialized) {
    std::lock_guard<std::mutex> lock(mutex_);
    const bool changed =
        (config_.displayParams != params) ||
        (config_.compareRaw != compareRaw) ||
        (config_.autoWindowInitialized != autoWindowInitialized);
    config_.displayParams = params;
    config_.compareRaw = compareRaw;
    config_.autoWindowInitialized = autoWindowInitialized;
    std::uint64_t mapVer = displayMappingVersion_.load(std::memory_order_acquire);
    if (changed) {
        mapVer = displayMappingVersion_.fetch_add(1, std::memory_order_acq_rel) + 1;
    }
    config_.displayMappingVersion = mapVer;
    return mapVer;
}

std::uint64_t LivePreviewPipeline::updateMetrologySnapshot(std::vector<proc::MeasurementItem> measurements,
                                                           const proc::EdgeDetectOptions &edgeOptions,
                                                           std::uint64_t cnrReferenceId) {
    std::lock_guard<std::mutex> lock(mutex_);
    config_.measurements = std::move(measurements);
    config_.edgeOptions = edgeOptions;
    config_.cnrReferenceId = cnrReferenceId;
    const std::uint64_t metVer = metrologyVersion_.fetch_add(1, std::memory_order_acq_rel) + 1;
    config_.metrologyVersion = metVer;
    return metVer;
}

void LivePreviewPipeline::requestResetSlidingAverage() {
    std::lock_guard<std::mutex> lock(mutex_);
    pendingResetSliding_ = true;
    configVersion_.fetch_add(1, std::memory_order_acq_rel);
}

void LivePreviewPipeline::requestResetRecursiveFilter() {
    std::lock_guard<std::mutex> lock(mutex_);
    pendingResetRecursive_ = true;
    configVersion_.fetch_add(1, std::memory_order_acq_rel);
}

void LivePreviewPipeline::setTestFrameHook(FrameWorkHook hook) {
    std::lock_guard<std::mutex> lock(mutex_);
    testHook_ = std::move(hook);
}

void LivePreviewPipeline::ensureWorkerStartedLocked() {
    if (workerStarted_ || stopRequested_) return;
    workerStarted_ = true;
    workerExited_.store(false, std::memory_order_release);
    // P1-15: Do NOT capture shared_from_this() strongly here (breaks worker_ <-> self cycle
    // that otherwise destroys joinable std::thread on itself -> std::terminate()!).
    worker_ = std::thread([this]() { workerLoop(); });
}

void LivePreviewPipeline::submitFrame(LivePreviewInput input) {
    if (input.rawBuffer.isNull()) return;
    if (input.receivedMonotonicMs <= 0) {
        input.receivedMonotonicMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count();
    }

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (stopRequested_) return;
        ensureWorkerStartedLocked();
        ++submittedCount_;
        if (pending_.has_value()) {
            // Bounded 1-slot pending queue: latest frame replaces unstarted pending frame
            // without canceling the currently computing in-flight frame!
            ++inputDroppedCount_;
            ++droppedCount_;
        }
        pending_ = std::move(input);
    }
    cv_.notify_one();
}

void LivePreviewPipeline::requestStopAsync() {
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopRequested_ = true;
        pending_.reset();
        receiverEpoch_.fetch_add(1, std::memory_order_acq_rel);
        latestOutput_.reset();
        uiNotificationPending_ = false;
        receiver_.clear();
        hasReceiver_ = false;
        onPresented_ = {};
    }
    cv_.notify_all();
}

bool LivePreviewPipeline::isWorkerExited() const noexcept {
    return workerExited_.load(std::memory_order_acquire);
}

void LivePreviewPipeline::joinBlocking() {
    std::thread toJoin;
    {
        std::lock_guard<std::mutex> lock(mutex_);
        stopRequested_ = true;
        pending_.reset();
        latestOutput_.reset();
        uiNotificationPending_ = false;
        if (worker_.joinable() && worker_.get_id() != std::this_thread::get_id()) {
            toJoin = std::move(worker_);
        }
    }
    cv_.notify_all();
    if (toJoin.joinable()) {
        toJoin.join();
    }
}

LivePipelineStats LivePreviewPipeline::stats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    LivePipelineStats s;
    s.submittedFrames = submittedCount_;
    s.processedFrames = processedCount_;
    s.droppedFrames = droppedCount_;
    s.inputDroppedFrames = inputDroppedCount_;
    s.outputDroppedFrames = outputDroppedCount_;
    s.streamGeneration = streamGeneration_.load(std::memory_order_acquire);
    s.configVersion = configVersion_.load(std::memory_order_acquire);
    s.displayMappingVersion = displayMappingVersion_.load(std::memory_order_acquire);
    s.metrologyVersion = metrologyVersion_.load(std::memory_order_acquire);
    s.hasPendingOutput = latestOutput_.has_value();
    s.slidingAverageCount = lastSlidingCount_;
    s.recursiveFrameCount = lastRecursiveCount_;
    s.lastProcessingMs = lastProcessingMs_;
    return s;
}

std::uint64_t LivePreviewPipeline::currentConfigVersion() const noexcept {
    return configVersion_.load(std::memory_order_acquire);
}

std::uint64_t LivePreviewPipeline::currentDisplayMappingVersion() const noexcept {
    return displayMappingVersion_.load(std::memory_order_acquire);
}

std::uint64_t LivePreviewPipeline::currentMetrologyVersion() const noexcept {
    return metrologyVersion_.load(std::memory_order_acquire);
}

std::uint64_t LivePreviewPipeline::currentStreamGeneration() const noexcept {
    return streamGeneration_.load(std::memory_order_acquire);
}

void LivePreviewPipeline::workerLoop() {
    using Clock = std::chrono::steady_clock;

    while (true) {
        LivePreviewInput input;
        LivePreviewConfig cfg;
        FrameWorkHook hook;
        bool resetSliding = false;
        bool resetRecursive = false;
        std::uint64_t droppedSnapshot = 0;

        {
            std::unique_lock<std::mutex> lock(mutex_);
            cv_.wait(lock, [this]() { return stopRequested_ || pending_.has_value(); });
            if (stopRequested_) break;
            input = std::move(*pending_);
            pending_.reset();
            cfg = config_;
            cfg.configVersion = configVersion_.load(std::memory_order_acquire);
            cfg.displayMappingVersion = displayMappingVersion_.load(std::memory_order_acquire);
            cfg.metrologyVersion = metrologyVersion_.load(std::memory_order_acquire);
            hook = testHook_;
            resetSliding = pendingResetSliding_;
            resetRecursive = pendingResetRecursive_;
            pendingResetSliding_ = false;
            pendingResetRecursive_ = false;
            droppedSnapshot = droppedCount_;
        }

        const auto t0 = Clock::now();
        try {
            if (hook) {
                hook(input);
            }

            // Detect stream boundary changes: pairId / runId / epoch / size / validBits
            const bool streamBoundaryChanged =
                (lastPairId_ != -1 && input.identity.pairId != lastPairId_) ||
                (!lastRunId_.empty() && input.identity.runId != lastRunId_) ||
                (lastEpoch_ != 0 && input.identity.epoch != lastEpoch_) ||
                (!lastSize_.isEmpty() && input.rawBuffer.size() != lastSize_) ||
                (lastValidBits_ != 0 && input.rawBuffer.validBits() != lastValidBits_);

            const bool calibChanged =
                !calibOptsEqual(lastCalibOpts_, cfg.calibOpts) ||
                lastCalibVersion_ != cfg.calibSnapshot.version;
            const bool slidingChanged =
                (lastSlidingEnabled_ != cfg.slidingAverageEnabled) ||
                (lastSlidingWindow_ != cfg.slidingAverageWindow);
            const bool recursiveChanged =
                (lastRecursiveEnabled_ != cfg.recursiveEnabled) ||
                !recursiveOptsEqual(lastRecursiveOpts_, cfg.recursiveOpts);

            std::uint64_t curGen = streamGeneration_.load(std::memory_order_acquire);
            if (streamBoundaryChanged) {
                curGen = streamGeneration_.fetch_add(1, std::memory_order_acq_rel) + 1;
                resetSliding = true;
                resetRecursive = true;
            }
            if (calibChanged) {
                resetSliding = true;
                resetRecursive = true;
            }
            if (slidingChanged) {
                resetSliding = true;
            }
            if (recursiveChanged) {
                resetRecursive = true;
            }

            if (resetSliding) {
                slidingAvg_.setWindowSize(cfg.slidingAverageWindow);
                slidingAvg_.reset();
            }
            if (resetRecursive) {
                recursiveFilter_.setOptions(cfg.recursiveOpts);
                recursiveFilter_.reset();
            }

            lastRunId_ = input.identity.runId;
            lastPairId_ = input.identity.pairId;
            lastEpoch_ = input.identity.epoch;
            lastSize_ = input.rawBuffer.size();
            lastValidBits_ = input.rawBuffer.validBits();
            lastCalibVersion_ = cfg.calibSnapshot.version;
            lastCalibOpts_ = cfg.calibOpts;
            lastSlidingEnabled_ = cfg.slidingAverageEnabled;
            lastSlidingWindow_ = cfg.slidingAverageWindow;
            lastRecursiveEnabled_ = cfg.recursiveEnabled;
            lastRecursiveOpts_ = cfg.recursiveOpts;

            // Sequential stateful preview pipeline off the UI thread!
            LiveFrameBundle bundle;
            bundle.rawBuffer = input.rawBuffer;
            bundle.processedBuffer = input.rawBuffer;
            bundle.hasProcessed = false;
            bundle.streamTitle = input.streamTitle;
            bundle.streamMeta = input.streamMeta;
            bundle.formatDescription = QStringLiteral("Mono%1 Live").arg(input.rawBuffer.validBits());
            bundle.identity = input.identity;
            bundle.identity.streamGeneration = curGen;
            bundle.identity.droppedBeforeFrame = droppedSnapshot;
            bundle.receivedMonotonicMs = input.receivedMonotonicMs;

            const bool anyCalib =
                cfg.calibOpts.enableDark || cfg.calibOpts.enableFlat || cfg.calibOpts.enableDefect;
            const bool calibActive =
                anyCalib && cfg.calibSnapshot.valid() &&
                ((cfg.calibOpts.enableDark && cfg.calibSnapshot.maps->hasDark()) ||
                 (cfg.calibOpts.enableFlat && cfg.calibSnapshot.maps->hasFlat()) ||
                 (cfg.calibOpts.enableDefect && cfg.calibSnapshot.maps->hasDefectMap()));
            if (calibActive || cfg.slidingAverageEnabled || cfg.recursiveEnabled) {
                cv::Mat curMat = input.rawBuffer.readOnlyMatView();
                QStringList tags;
                if (calibActive) {
                    const auto &m=input.imageMap;
                    if(input.previewSource && m.valid() && input.previewSource->size()==size_t(m.rawW)*m.rawH) {
                        cv::Mat full(m.rawH,m.rawW,CV_16UC1,const_cast<std::uint16_t*>(input.previewSource->data()));
                        auto calibrated=proc::applyCalibrationPipeline(full,*cfg.calibSnapshot.maps,cfg.calibOpts);
                        // Use separate destinations so even a no-op calibration cannot mutate the sensor buffer.
                        cv::Mat rotated,flipped;
                        if(m.turns)cv::rotate(calibrated,rotated,m.turns==1?cv::ROTATE_90_CLOCKWISE:
                            m.turns==2?cv::ROTATE_180:cv::ROTATE_90_COUNTERCLOCKWISE);
                        else rotated=calibrated;
                        if(m.flipX||m.flipY)cv::flip(rotated,flipped,m.flipX?(m.flipY?-1:1):0);
                        else flipped=rotated;
                        curMat=flipped(cv::Rect(m.x,m.y,m.w,m.h)).clone();
                    } else {
                        curMat = proc::applyCalibrationPipeline(curMat, *cfg.calibSnapshot.maps, cfg.calibOpts);
                    }
                    tags << QStringLiteral("软校准");
                }
                if (cfg.slidingAverageEnabled) {
                    curMat = slidingAvg_.pushFrame(curMat);
                    tags << QStringLiteral("帧均(%1/%2)")
                                .arg(slidingAvg_.currentCount())
                                .arg(slidingAvg_.windowSize());
                }
                if (cfg.recursiveEnabled) {
                    curMat = recursiveFilter_.pushFrame(curMat);
                    tags << QStringLiteral("递归(%1帧)").arg(recursiveFilter_.frameCount());
                }
                if (!tags.isEmpty() && !curMat.empty() &&
                    (curMat.depth() == CV_8U || curMat.depth() == CV_16U || curMat.depth() == CV_32F)) {
                    const QString tagJoined = tags.join(QStringLiteral("+"));
                    bundle.processedBuffer = ImageBuffer::fromCvMatMove(
                        std::move(curMat), input.rawBuffer.validBits(),
                        IntensitySemantics::NormalizedLinear);
                    bundle.hasProcessed = true;
                    bundle.filterTag = tagJoined;
                    bundle.streamMeta = input.streamMeta.isEmpty()
                                            ? tagJoined
                                            : (input.streamMeta + QStringLiteral(" · ") + tagJoined);
                    bundle.formatDescription =
                        QStringLiteral("Mono%1 Live·%2").arg(input.rawBuffer.validBits()).arg(tagJoined);
                }
            }

            // Active display domain (respects compareRaw on the exact same LiveFrameBundle!)
            const ImageBuffer &activeBuf =
                (cfg.compareRaw && bundle.hasProcessed) ? bundle.rawBuffer : bundle.workingBuffer();

            // Compute stats, display image, and measurements strictly from the SAME frame bundle!
            CachedBufferStats frameStats = computeBufferStats(activeBuf, 256);

            DisplayMappingParams appliedMapping = cfg.displayParams;
            bool usedAutoWl = false;
            if (!cfg.autoWindowInitialized) {
                appliedMapping = DisplayPreparationService::computeAutoWindowLevel(
                    activeBuf, 0.005, 0.995, cfg.displayParams.gamma, cfg.displayParams.invert);
                usedAutoWl = true;
                // Record initialized auto-WL ONLY if user did not manually change display mapping mid-frame!
                std::lock_guard<std::mutex> lock(mutex_);
                if (!config_.autoWindowInitialized &&
                    displayMappingVersion_.load(std::memory_order_acquire) == cfg.displayMappingVersion) {
                    config_.displayParams = appliedMapping;
                    config_.autoWindowInitialized = true;
                } else {
                    usedAutoWl = false;
                }
            }

            QImage displayImg = DisplayPreparationService::renderDisplayImage(activeBuf, appliedMapping);

            std::vector<proc::MeasurementItem> recomputedMeas;
            if (!cfg.measurements.empty()) {
                recomputedMeas = DisplayPreparationService::computeMeasurementsSync(
                    bundle.workingBuffer(), cfg.measurements, cfg.edgeOptions, cfg.cnrReferenceId);
            }

            const double ms = std::chrono::duration<double, std::milli>(Clock::now() - t0).count();

            LivePresentedPacket pkt;
            pkt.bundle = std::move(bundle);
            pkt.stats = std::move(frameStats);
            pkt.displayImage = std::move(displayImg);
            pkt.appliedMapping = appliedMapping;
            pkt.appliedCompareRaw = cfg.compareRaw;
            pkt.usedInitialAutoWl = usedAutoWl;
            pkt.measurements = std::move(recomputedMeas);
            pkt.streamGeneration = curGen;
            pkt.configVersion = cfg.configVersion;
            pkt.displayMappingVersion = cfg.displayMappingVersion;
            pkt.metrologyVersion = cfg.metrologyVersion;
            pkt.processingMs = ms;

            QPointer<QObject> notifyRecv;
            std::uint64_t expectedEpoch = 0;
            bool postQtNotify = false;
            PresentCallback directCb;

            {
                std::lock_guard<std::mutex> lock(mutex_);
                if (stopRequested_) break;
                ++processedCount_;
                pkt.processedSequence = processedCount_;
                lastSlidingCount_ = slidingAvg_.currentCount();
                lastRecursiveCount_ = recursiveFilter_.frameCount();
                lastProcessingMs_ = ms;

                if (onPresented_) {
                    if (hasReceiver_) {
                        if (receiver_) {
                            if (latestOutput_.has_value()) {
                                // Bounded 1-slot output mailbox: replace unconsumed older frame immediately
                                // so UI output memory & backlog NEVER grow unbounded!
                                ++outputDroppedCount_;
                                ++droppedCount_;
                            }
                            pkt.totalDroppedCount = droppedCount_;
                            latestOutput_ = std::move(pkt);
                            if (!uiNotificationPending_) {
                                uiNotificationPending_ = true;
                                notifyRecv = receiver_;
                                expectedEpoch = receiverEpoch_.load(std::memory_order_acquire);
                                postQtNotify = true;
                            }
                        }
                    } else {
                        pkt.totalDroppedCount = droppedCount_;
                        directCb = onPresented_;
                    }
                }
            }

            if (postQtNotify && notifyRecv) {
                std::weak_ptr<LivePreviewPipeline> weakSelf = weak_from_this();
                if (weakSelf.expired()) break;
                QMetaObject::invokeMethod(
                    notifyRecv,
                    [weakSelf, notifyRecv, expectedEpoch]() {
                        if (!notifyRecv) return;
                        auto self = weakSelf.lock();
                        if (!self) return;
                        std::optional<LivePresentedPacket> toDeliver;
                        PresentCallback cb;
                        {
                            std::lock_guard<std::mutex> lock(self->mutex_);
                            // F2: Check receiverEpoch_ FIRST before modifying any shared state!
                            // A stale-epoch notification must be a pure no-op so it NEVER clears
                            // uiNotificationPending_ or latestOutput_ belonging to a rebound receiver.
                            if (self->receiverEpoch_.load(std::memory_order_acquire) != expectedEpoch) {
                                return;
                            }
                            self->uiNotificationPending_ = false;
                            if (self->stopRequested_ ||
                                !self->onPresented_ ||
                                !self->latestOutput_.has_value()) {
                                self->latestOutput_.reset();
                                return;
                            }
                            toDeliver = std::move(self->latestOutput_);
                            self->latestOutput_.reset();
                            cb = self->onPresented_;
                        }
                        if (cb && toDeliver.has_value()) {
                            cb(std::move(*toDeliver));
                        }
                    },
                    Qt::QueuedConnection);
            } else if (directCb) {
                // Guard against directCb releasing the final shared_ptr on this worker thread!
                const std::weak_ptr<LivePreviewPipeline> aliveCheck = weak_from_this();
                directCb(std::move(pkt));
                if (aliveCheck.expired()) {
                    return;
                }
            }
        } catch (const std::exception &ex) {
            ct::logging::warn("pipeline", "LivePreviewPipeline exception: {}", ex.what());
        } catch (...) {
            ct::logging::warn("pipeline", "LivePreviewPipeline unknown exception");
        }
    }

    workerExited_.store(true, std::memory_order_release);
    if (runtime_) {
        runtime_->notifyManagedStreamExited();
    }
}

} // namespace ct::imaging
