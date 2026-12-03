#include "DLineDetector.h"

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

namespace ct::acq {
namespace {

void synthesizeLinePixels(std::uint16_t *dst, int channels, int rows,
                          double kv, double microAmp, double angleDeg,
                          double szMm, std::uint64_t lineSeq) {
    const double rad = angleDeg * 3.14159265358979323846 / 180.0;
    const double centerShift = std::sin(rad) * (channels * 0.18);
    const double cx = channels * 0.5 + centerShift;
    const double rOuter = channels * 0.28;
    const double zMod = 0.75 + 0.25 * std::cos(szMm * 0.08);
    const double flux = std::clamp((kv / 200.0) * (microAmp / 250.0), 0.3, 1.8);
    const double air = std::clamp(50000.0 * flux, 9000.0, 63000.0);

    for (int r = 0; r < rows; ++r) {
        auto *rowPtr = dst + static_cast<std::size_t>(r) * channels;
        const double rowFactor = 1.0 - 0.03 * r;
        for (int c = 0; c < channels; ++c) {
            const double dx = (c - cx) / rOuter;
            double path = 0.0;
            if (std::abs(dx) < 1.0) {
                path = 2.0 * std::sqrt(1.0 - dx * dx) * zMod;
            }
            const double atten = std::exp(-path * 0.9);
            const int signedHash =
                static_cast<int>((static_cast<std::uint64_t>(c) * 73ULL +
                                  static_cast<std::uint64_t>(r) * 31ULL +
                                  lineSeq * 19ULL) &
                                 31ULL) -
                16;
            const double noise = static_cast<double>(signedHash) * 12.0;
            const double val =
                std::clamp(air * atten * rowFactor + 500.0 + noise, 100.0, 65535.0);
            rowPtr[c] = static_cast<std::uint16_t>(std::lround(val));
        }
    }
}

} // namespace

struct DLineDetector::Impl {
    DLineAdapterOptions opts;
    mutable std::mutex mutex;
    std::condition_variable dataCv;

    DetectorSnapshot snap;
    std::deque<LineBlock> queue;
    std::vector<LineSampleMeta> pendingLines;
    std::vector<std::uint16_t> pendingPixels;

    std::uint64_t nextBlockSeq = 0;
    std::uint64_t nextLineSeq = 0;
    std::string activeRunId;
    PairId activePair = PairId::P600_LINE;

    double simKv = 300.0;
    double simMicroAmp = 500.0;
    bool injectMissing = false;
    bool injectDuplicate = false;

    bool stoppingFreeRun = true;
    std::thread freeRunThread;

    explicit Impl(DLineAdapterOptions options) : opts(std::move(options)) {
        snap.identity.logicalId = "DLINE";
        snap.identity.vendor = "IndustrialLDA";
        snap.identity.model = "LDA-512x2-16bit";
        snap.identity.serialNumber = opts.expectedSerial;
        snap.identity.sdkOrFirmwareVersion =
            opts.useRealHardware ? "H04-Unconfirmed" : "SIM-LDA-1.0";
        snap.identity.simulated = !opts.useRealHardware;
        snap.identity.hardwareConfirmed = !opts.useRealHardware;

        snap.capabilities.known = !opts.useRealHardware;
        snap.capabilities.isLineDetector = true;
        snap.capabilities.supportsExposureTime = false;
        snap.capabilities.supportsHardwareTriggerId = true;
        snap.capabilities.supportsDeviceTimestamp = true;
        snap.capabilities.supportsInternalOffsetCal = true;
        snap.capabilities.supportsInternalGainCal = true;

        // Mode 0: Single-row 512ch; Mode 1: Dual-row 512chx2 (preserves multi-row!)
        snap.capabilities.modes.push_back(
            {0, "LDA 512ch Single-Row", 512, 1, 512, 1, 1, 16, 10.0, 2000.0,
             200.0, true,
             {TriggerMode::ExternalHardware, TriggerMode::FreeRunning,
              TriggerMode::SoftwareHandshake}});
        snap.capabilities.modes.push_back(
            {1, "LDA 512ch Dual-Row", 512, 2, 512, 1, 1, 16, 10.0, 1000.0,
             150.0, true,
             {TriggerMode::ExternalHardware, TriggerMode::FreeRunning}});

        snap.internalCalibrationAvailable = !opts.useRealHardware;
    }

    ~Impl() { stopFreeRunner(); }

    void stopFreeRunner() {
        {
            std::lock_guard<std::mutex> lock(mutex);
            stoppingFreeRun = true;
        }
        if (freeRunThread.joinable()) {
            freeRunThread.join();
        }
    }

    const DetectorModeCap *currentMode() const {
        for (const auto &m : snap.capabilities.modes) {
            if (m.modeId == snap.activeConfig.modeId) return &m;
        }
        return snap.capabilities.modes.empty() ? nullptr : &snap.capabilities.modes.front();
    }

    bool appendTriggeredLineLocked(std::optional<std::uint64_t> trigId,
                                   std::optional<double> angleDeg,
                                   std::optional<double> szMm,
                                   std::optional<double> dzMm) {
        if (!snap.acquiring || snap.acquisitionEpoch == 0) return false;
        const auto *mode = currentMode();
        if (!mode) return false;

        if (injectMissing) {
            injectMissing = false;
            ++nextLineSeq; // Deliberately skip a line sequence (T13/T17)!
        }
        std::uint64_t lineSeq = ++nextLineSeq;
        if (injectDuplicate && lineSeq > 1) {
            injectDuplicate = false;
            lineSeq = nextLineSeq - 1; // Deliberate duplicate sequence (T17)!
        }

        LineSampleMeta meta;
        meta.lineSequence = lineSeq;
        meta.triggerId = trigId;
        meta.actualSzMm = szMm;
        meta.actualDzMm = dzMm;
        meta.actualAngleDeg = angleDeg;
        meta.valid = true;
        pendingLines.push_back(meta);

        const int ch = mode->channels;
        const int rows = mode->height;
        const std::size_t oldSize = pendingPixels.size();
        pendingPixels.resize(oldSize + static_cast<std::size_t>(ch * rows));
        synthesizeLinePixels(pendingPixels.data() + oldSize, ch, rows, simKv,
                             simMicroAmp, angleDeg.value_or(0.0),
                             szMm.value_or(0.0), lineSeq);

        const int blockTarget = std::max(1, opts.linesPerBlock);
        if (static_cast<int>(pendingLines.size()) >= blockTarget) {
            flushPendingBlockLocked(ch, rows);
        }
        return true;
    }

    void flushPendingBlockLocked(int ch, int rows) {
        if (pendingLines.empty()) return;
        const std::size_t blockBytes = pendingPixels.size() * sizeof(std::uint16_t);
        if (queue.size() >= snap.activeConfig.maxQueueItems ||
            snap.queuedBytes + blockBytes > snap.activeConfig.maxQueueBytes) {
            if (snap.activeConfig.policy == QueuePolicy::LatestPreview && !queue.empty()) {
                snap.queuedBytes -= queue.front().pixels->size() * sizeof(std::uint16_t);
                queue.pop_front();
                ++snap.droppedCount;
            } else {
                snap.acquiring = false;
                snap.connection = ConnectionState::Faulted;
                snap.lastError = ErrorInfo::make(
                    ErrorCategory::Storage, "DLINE", "LineQueue",
                    "线阵探测器无损接收队列溢出，已停止采样", 409, false);
                pendingLines.clear();
                pendingPixels.clear();
                dataCv.notify_all();
                return;
            }
        }

        LineBlock blk;
        blk.identity.runId = activeRunId;
        blk.identity.pairId = activePair;
        blk.identity.detectorId = DetectorId::DLINE;
        blk.identity.acquisitionEpoch = snap.acquisitionEpoch;
        blk.identity.sequence = ++nextBlockSeq;
        blk.identity.deviceHardwareSequence = blk.identity.sequence;
        blk.startLineSequence = pendingLines.front().lineSequence;
        blk.lineCount = static_cast<int>(pendingLines.size());
        blk.channels = ch;
        blk.detectorRows = rows;
        blk.strideBytes = static_cast<std::size_t>(ch * rows) * sizeof(std::uint16_t);
        blk.validBits = 16;
        blk.timing.deviceClockTicks = blk.startLineSequence * 1000ULL;
        blk.timing.hostMonotonic = SteadyClock::now();
        blk.timing.hostUtc = SystemClock::now();
        blk.timing.origin = TimestampOrigin::DeviceHardwareClock;
        blk.timing.timeSynchronized = true;
        blk.corrections = snap.correctionState;
        blk.perLineAssociation = std::move(pendingLines);
        blk.pixels = std::make_shared<const std::vector<std::uint16_t>>(
            std::move(pendingPixels));
        pendingLines.clear();
        pendingPixels.clear();

        snap.receivedCount += static_cast<std::uint64_t>(blk.lineCount);
        snap.queuedBytes += blockBytes;
        queue.push_back(std::move(blk));
        snap.queuedItems = queue.size();
        snap.updatedAt = SteadyClock::now();
        dataCv.notify_all();

        if (snap.activeConfig.targetCount > 0 &&
            snap.receivedCount >= snap.activeConfig.targetCount) {
            snap.acquiring = false;
        }
    }
};

DLineDetector::DLineDetector(DLineAdapterOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

DLineDetector::~DLineDetector() = default;

DetectorSnapshot DLineDetector::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    DetectorSnapshot copy = impl_->snap;
    if (!impl_->opts.useRealHardware && copy.connection == ConnectionState::Connected &&
        copy.quality == DataQuality::Fresh) {
        copy.updatedAt = SteadyClock::now();
    }
    return copy;
}

CommandResult DLineDetector::connect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware) {
        impl_->snap.connection = ConnectionState::Disconnected;
        impl_->snap.quality = DataQuality::Unknown;
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "DLINE", "connect",
            "H04 线阵探测器厂商 SDK 与电气触发协议尚未确认，禁止真实启用", 0, true);
        return CommandResult::rejected(impl_->snap.lastError);
    }
    impl_->snap.connection = ConnectionState::Connected;
    impl_->snap.quality = DataQuality::Fresh;
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->snap.lastError = ErrorInfo::none();
    return CommandResult::success();
}

CommandResult DLineDetector::disconnect() {
    impl_->stopFreeRunner();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    impl_->snap.acquiring = false;
    impl_->snap.acquisitionEpoch = 0;
    impl_->queue.clear();
    impl_->pendingLines.clear();
    impl_->pendingPixels.clear();
    impl_->snap.queuedItems = 0;
    impl_->snap.queuedBytes = 0;
    return CommandResult::success();
}

CommandResult DLineDetector::configure(const DetectorConfigureParams &params,
                                       const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "DLINE", "configure",
                            "DLINE 未连接"),
            req.commandId);
    }
    const DetectorModeCap *matched = nullptr;
    for (const auto &m : impl_->snap.capabilities.modes) {
        if (m.modeId == params.modeId) {
            matched = &m;
            break;
        }
    }
    if (!matched) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "DLINE",
                            "configure", "不支持的线阵模式 ID"),
            req.commandId);
    }
    if (params.rateHz < matched->minRateHz || params.rateHz > matched->maxRateHz) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "DLINE", "configure",
                            "线阵行频超出当前模式允许范围"),
            req.commandId);
    }
    impl_->snap.activeConfig = params;
    impl_->snap.correctionState = {
        !params.enableOffsetCorr && !params.enableGainCorr && !params.enableDefectCorr,
        params.enableOffsetCorr, params.enableGainCorr, params.enableDefectCorr,
        false, false};
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult DLineDetector::prepare(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "DLINE", "prepare",
                            "DLINE 未连接或处于故障态"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult DLineDetector::start(std::uint64_t acquisitionEpoch,
                                   const CommandRequest &req) {
    impl_->stopFreeRunner();
    bool launchFreeRun = false;
    double rateHz = 100.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->snap.connection != ConnectionState::Connected) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, "DLINE", "start",
                                "DLINE 未就绪"),
                req.commandId);
        }
        impl_->queue.clear();
        impl_->pendingLines.clear();
        impl_->pendingPixels.clear();
        impl_->snap.queuedItems = 0;
        impl_->snap.queuedBytes = 0;
        impl_->snap.receivedCount = 0;
        impl_->snap.deliveredCount = 0;
        impl_->snap.droppedCount = 0;
        impl_->nextBlockSeq = 0;
        impl_->nextLineSeq = 0;
        impl_->activeRunId = req.runId;
        impl_->activePair = req.lease.pair;
        impl_->snap.acquisitionEpoch = acquisitionEpoch;
        impl_->snap.acquiring = true;
        impl_->snap.updatedAt = SteadyClock::now();
        if (impl_->snap.activeConfig.trigger == TriggerMode::FreeRunning) {
            impl_->stoppingFreeRun = false;
            launchFreeRun = true;
            rateHz = std::max(10.0, impl_->snap.activeConfig.rateHz);
        }
    }
    if (launchFreeRun) {
        impl_->freeRunThread = std::thread([this, rateHz]() {
            const auto interval = std::chrono::microseconds(
                static_cast<long long>(1000000.0 / rateHz));
            for (;;) {
                {
                    std::lock_guard<std::mutex> lock(impl_->mutex);
                    if (impl_->stoppingFreeRun || !impl_->snap.acquiring) break;
                    impl_->appendTriggeredLineLocked(std::nullopt, 0.0, 0.0, 0.0);
                }
                std::this_thread::sleep_for(interval);
            }
        });
    }
    return CommandResult::success(req.commandId);
}

CommandResult DLineDetector::softwareTrigger(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->appendTriggeredLineLocked(std::nullopt, 0.0, 0.0, 0.0)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "DLINE", "softwareTrigger",
                            "DLINE 未处于采集中"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult DLineDetector::onHardwareTrigger(std::uint64_t triggerId,
                                               double encoderAngleDeg,
                                               double szMm,
                                               double dzMm) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (!impl_->appendTriggeredLineLocked(triggerId, encoderAngleDeg, szMm, dzMm)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "DLINE", "onHardwareTrigger",
                            "DLINE 未处于有效采集代次"));
    }
    return CommandResult::success();
}

CommandResult DLineDetector::stop(std::uint64_t commandId) {
    impl_->stopFreeRunner();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (const auto *mode = impl_->currentMode()) {
        if (!impl_->pendingLines.empty() && impl_->snap.acquisitionEpoch != 0) {
            impl_->flushPendingBlockLocked(mode->channels, mode->height);
        }
    }
    impl_->snap.acquiring = false;
    impl_->snap.acquisitionEpoch = 0;
    impl_->pendingLines.clear();
    impl_->pendingPixels.clear();
    impl_->snap.updatedAt = SteadyClock::now();
    impl_->dataCv.notify_all();
    return CommandResult::success(commandId);
}

std::optional<ImageFrame> DLineDetector::pollFrame(std::chrono::milliseconds) {
    return std::nullopt; // Line detector never pretends to be an area frame stream
}

std::optional<LineBlock> DLineDetector::pollLineBlock(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->dataCv.wait_for(lock, timeout, [this]() {
        return !impl_->queue.empty() || !impl_->snap.acquiring;
    });
    if (impl_->queue.empty()) {
        return std::nullopt;
    }
    LineBlock out = std::move(impl_->queue.front());
    impl_->queue.pop_front();
    impl_->snap.queuedItems = impl_->queue.size();
    const std::size_t bytes = out.pixels ? out.pixels->size() * sizeof(std::uint16_t) : 0;
    impl_->snap.queuedBytes =
        impl_->snap.queuedBytes > bytes ? impl_->snap.queuedBytes - bytes : 0;
    impl_->snap.deliveredCount += static_cast<std::uint64_t>(out.lineCount);
    return out;
}

CommandResult DLineDetector::runInternalCalibration(bool, int,
                                                    const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware || impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(impl_->opts.useRealHardware ? ErrorCategory::CapabilityUnsupported
                                                        : ErrorCategory::NotReady,
                            "DLINE", "runInternalCalibration",
                            impl_->opts.useRealHardware
                                ? "H04 线阵探测器实机 SDK 未确认，禁止模拟内部校准成功"
                                : "DLINE 未连接，无法执行内部校准",
                            0, impl_->opts.useRealHardware),
            req.commandId);
    }
    impl_->snap.internalCalibrationAvailable = true;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult DLineDetector::confirmCalibrationXRay(bool) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->opts.useRealHardware || impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(impl_->opts.useRealHardware ? ErrorCategory::CapabilityUnsupported
                                                        : ErrorCategory::NotReady,
                            "DLINE", "confirmCalibrationXRay",
                            "DLINE 未连接或实机协议未确认"));
    }
    return CommandResult::success();
}

void DLineDetector::setSimulatedSourceFlux(double kv, double microAmp) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->simKv = kv;
    impl_->simMicroAmp = microAmp;
}

void DLineDetector::injectMissingLineOnce() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectMissing = true;
}

void DLineDetector::injectDuplicateSequenceOnce() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->injectDuplicate = true;
}

} // namespace ct::acq
