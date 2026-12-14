#include "VarexD4343Adapter.h"
#include "AutoExposure.h"

#include <varex4343he/Detector.h>

#include <algorithm>
#include <cmath>
#include <deque>
#include <mutex>

namespace ct::acq {
namespace {

ErrorInfo mapVarexError(const varex4343he::Result &res) {
    if (res) return ErrorInfo::none();
    ErrorCategory cat = ErrorCategory::Unknown;
    bool field = false;
    switch (res.code) {
    case varex4343he::ErrorCode::InvalidArgument:
        cat = ErrorCategory::InvalidArgument;
        break;
    case varex4343he::ErrorCode::InvalidState:
    case varex4343he::ErrorCode::TemplateMismatch:
        cat = ErrorCategory::NotReady;
        break;
    case varex4343he::ErrorCode::Unsupported:
    case varex4343he::ErrorCode::SdkUnavailable:
        cat = ErrorCategory::CapabilityUnsupported;
        break;
    case varex4343he::ErrorCode::Busy:
        cat = ErrorCategory::Busy;
        break;
    case varex4343he::ErrorCode::Timeout:
    case varex4343he::ErrorCode::Disconnected:
        cat = ErrorCategory::Transport;
        field = true;
        break;
    case varex4343he::ErrorCode::Canceled:
        cat = ErrorCategory::Canceled;
        break;
    case varex4343he::ErrorCode::BufferOverflow:
    case varex4343he::ErrorCode::IoError:
        cat = ErrorCategory::Storage;
        break;
    case varex4343he::ErrorCode::FrameLost:
    case varex4343he::ErrorCode::SdkError:
    case varex4343he::ErrorCode::InternalError:
        cat = ErrorCategory::HardwareFault;
        field = true;
        break;
    case varex4343he::ErrorCode::None:
        return ErrorInfo::none();
    }
    return ErrorInfo::make(cat, "D4343", res.operation, res.message,
                           res.nativeCode, field);
}

std::shared_ptr<const std::vector<std::uint16_t>> makePhantomFrame(
    int width, int height, double kv, double microAmp, double angleDeg,
    std::uint64_t seq) {
    const int w = std::clamp(width, 16, 512);
    const int h = std::clamp(height, 16, 512);
    auto buf = std::make_shared<std::vector<std::uint16_t>>(
        static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
    const double rad = angleDeg * 3.14159265358979323846 / 180.0;
    const double cx = w * 0.5 + std::sin(rad) * (w * 0.16);
    const double cy = h * 0.5;
    const double rOuter = std::min(w, h) * 0.32;
    const double rHole = rOuter * 0.36;
    const double fluxScale = std::clamp((kv / 160.0) * (microAmp / 200.0), 0.25, 1.8);
    const double airLevel = std::clamp(48000.0 * fluxScale, 8000.0, 58000.0);

    for (int y = 0; y < h; ++y) {
        auto *row = buf->data() + static_cast<std::size_t>(y) * w;
        const double dy = (y - cy) / rOuter;
        for (int x = 0; x < w; ++x) {
            const double dx = (x - cx) / rOuter;
            const double d2 = dx * dx + dy * dy;
            double path = 0.0;
            if (d2 < 1.0) {
                path = 2.0 * std::sqrt(1.0 - d2);
                const double hx = (x - (cx + std::cos(rad) * rOuter * 0.35)) / rHole;
                const double hy = (y - cy) / rHole;
                if (hx * hx + hy * hy < 1.0) {
                    path *= 0.38;
                }
            }
            const double atten = std::exp(-path * 0.92);
            const int signedHash =
                static_cast<int>((static_cast<std::uint64_t>(x) * 131ULL +
                                  static_cast<std::uint64_t>(y) * 97ULL +
                                  seq * 53ULL) &
                                 63ULL) -
                32;
            const double noise = static_cast<double>(signedHash) * 14.0;
            const double val = std::clamp(airLevel * atten + 600.0 + noise, 120.0, 65535.0);
            row[x] = static_cast<std::uint16_t>(std::lround(val));
        }
    }
    return buf;
}

} // namespace

struct VarexD4343Adapter::Impl {
    struct PendingTrigger {
        std::uint64_t triggerId = 0;
        double angleDeg = 0.0;
        double szMm = 0.0;
        double dzMm = 0.0;
    };

    D4343AdapterOptions opts;
    std::unique_ptr<varex4343he::Detector> detector;

    mutable std::mutex mutex;
    DetectorConfigureParams activeCfg;
    CorrectionState corrState{false, true, true, true, false, false};
    std::uint64_t currentEpoch = 0;
    std::uint64_t contextRevision = 0;
    std::string activeRunId;
    PairId activePair = PairId::P300_AREA;
    bool staleOverride = false;
    SteadyClock::time_point lastFreshAt{};

    double simKv = 120.0;
    double simMicroAmp = 150.0;
    double simAngleDeg = 0.0;
    bool simCalibratedExposureModel = false;
    std::deque<PendingTrigger> pendingHwTriggers;
    std::deque<ImageFrame> externalTrigFrames;

    explicit Impl(D4343AdapterOptions options) : opts(std::move(options)) {
        rebuildDetector();
    }

    void rebuildDetector() {
        if (opts.useRealHardware) {
            detector = std::make_unique<varex4343he::Detector>(
                varex4343he::makeVcpBackend());
        } else {
            varex4343he::SimulatedOptions sim{};
            sim.failConnect = opts.simFailConnect;
            sim.disconnectAfterFrames = opts.simDisconnectAfterFrames;
            sim.loseFrame = opts.simLoseFrame;
            sim.stallFrames = opts.simStallFrames;
            detector = std::make_unique<varex4343he::Detector>(
                varex4343he::makeSimulatedBackend(sim));
        }
    }
};

VarexD4343Adapter::VarexD4343Adapter(D4343AdapterOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VarexD4343Adapter::~VarexD4343Adapter() {
    if (impl_ && impl_->detector) {
        (void)impl_->detector->stop();
        (void)impl_->detector->disconnect();
    }
}

DetectorSnapshot VarexD4343Adapter::snapshot() const {
    const auto raw = impl_->detector->snapshot();
    std::lock_guard<std::mutex> lock(impl_->mutex);

    DetectorSnapshot snap;
    snap.identity.logicalId = "D4343";
    snap.identity.vendor = "Varex Imaging";
    snap.identity.model = "PaxScan 4343HE";
    // Never backfill expectedSerial when real VCP reports an empty identity.
    // Simulated mode uses configured expectedSerial to match simulated catalog defaults.
    snap.identity.serialNumber =
        impl_->opts.useRealHardware ? raw.device.identity : impl_->opts.expectedSerial;
    snap.identity.sdkOrFirmwareVersion = raw.device.sdkVersion;
    snap.identity.simulated = !impl_->opts.useRealHardware;
    snap.identity.hardwareConfirmed =
        !impl_->opts.useRealHardware ||
        (!raw.device.identity.empty() && !raw.device.modes.empty());

    switch (raw.state) {
    case varex4343he::State::Disconnected:
        snap.connection = ConnectionState::Disconnected;
        snap.quality = DataQuality::Unknown;
        break;
    case varex4343he::State::Connecting:
        snap.connection = ConnectionState::Connecting;
        snap.quality = DataQuality::Unknown;
        break;
    case varex4343he::State::Ready:
    case varex4343he::State::Acquiring:
    case varex4343he::State::Calibrating:
        snap.connection = ConnectionState::Connected;
        snap.quality = impl_->staleOverride ? DataQuality::Stale : DataQuality::Fresh;
        break;
    case varex4343he::State::Faulted:
        snap.connection = ConnectionState::Faulted;
        snap.quality = DataQuality::Stale;
        break;
    }
    if (snap.connection == ConnectionState::Connected && snap.quality == DataQuality::Fresh) {
        if (!impl_->opts.useRealHardware || impl_->lastFreshAt == SteadyClock::time_point{}) {
            impl_->lastFreshAt = SteadyClock::now();
        }
        snap.updatedAt = impl_->lastFreshAt;
    } else {
        snap.updatedAt = impl_->lastFreshAt;
    }
    snap.acquiring = (raw.state == varex4343he::State::Acquiring);
    snap.calibrating = (raw.state == varex4343he::State::Calibrating);
    snap.acquisitionEpoch = impl_->currentEpoch;
    snap.contextRevision = impl_->contextRevision;
    snap.activeConfig = impl_->activeCfg;
    snap.correctionState = impl_->corrState;
    snap.internalCalibrationAvailable = raw.device.calibration.available;

    snap.capabilities.known = (snap.connection == ConnectionState::Connected);
    snap.capabilities.isLineDetector = false;
    snap.capabilities.supportsExposureTime = false; // Section 9.2 strict contract
    snap.capabilities.supportsHardwareTriggerId = false;
    snap.capabilities.supportsDeviceTimestamp = false;
    snap.capabilities.supportsInternalOffsetCal = true;
    snap.capabilities.supportsInternalGainCal = true;
    for (const auto &m : raw.device.modes) {
        DetectorModeCap cap;
        cap.modeId = m.id;
        cap.name = m.description;
        cap.width = m.width;
        cap.height = m.height;
        cap.binX = m.binX > 0 ? m.binX : 1;
        cap.binY = m.binY > 0 ? m.binY : 1;
        cap.validBits = m.validBits;
        cap.minRateHz = 0.5;
        cap.maxRateHz = m.maximumFrameRate > 0 ? m.maximumFrameRate : m.nominalFrameRate;
        cap.nominalRateHz = m.nominalFrameRate > 0 ? m.nominalFrameRate : 10.0;
        cap.continuousSupported = m.continuous;
        for (const auto t : m.triggers) {
            if (t == varex4343he::Trigger::FreeRunning)
                cap.supportedTriggers.push_back(TriggerMode::FreeRunning);
            else if (t == varex4343he::Trigger::Software)
                cap.supportedTriggers.push_back(TriggerMode::SoftwareHandshake);
            else if (t == varex4343he::Trigger::External)
                cap.supportedTriggers.push_back(TriggerMode::ExternalHardware);
        }
        snap.capabilities.modes.push_back(std::move(cap));
    }

    snap.receivedCount = raw.statistics.receivedFrames + impl_->externalTrigFrames.size();
    snap.deliveredCount = raw.statistics.deliveredFrames;
    snap.droppedCount = raw.statistics.droppedFrames;
    snap.queuedItems = raw.statistics.queuedFrames + impl_->externalTrigFrames.size();
    snap.queuedBytes = raw.statistics.queuedBytes;
    snap.lastError = mapVarexError(raw.lastError);
    return snap;
}

CommandResult VarexD4343Adapter::connect() {
    {std::lock_guard<std::mutex> lock(impl_->mutex);++impl_->contextRevision;}
    varex4343he::ConnectionOptions conn;
    conn.sdkDirectory = impl_->opts.sdkDirectory;
    conn.configurationDirectory = impl_->opts.configDirectory;
    conn.workingDirectory = impl_->opts.workDirectory;
    const auto res = impl_->detector->connect(conn).get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res));
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lastFreshAt = SteadyClock::now();
    }
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::disconnect() {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ++impl_->contextRevision;
        impl_->pendingHwTriggers.clear();
        impl_->externalTrigFrames.clear();
    }
    const auto res = impl_->detector->disconnect().get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::configure(const DetectorConfigureParams &params,
                                           const CommandRequest &req) {
    {std::lock_guard<std::mutex> lock(impl_->mutex);++impl_->contextRevision;}
    varex4343he::AcquisitionOptions vopt;
    vopt.mode = params.modeId;
    vopt.frameRate = params.rateHz;
    vopt.frameCount = params.targetCount;
    vopt.queueFrames = std::max<std::size_t>(4, params.maxQueueItems);
    vopt.queueBytes = std::max<std::size_t>(16ULL * 1024ULL * 1024ULL, params.maxQueueBytes);
    vopt.queuePolicy = params.policy == QueuePolicy::Lossless
                           ? varex4343he::QueuePolicy::Lossless
                           : varex4343he::QueuePolicy::LatestPreview;
    if (params.trigger == TriggerMode::FreeRunning) {
        vopt.trigger = varex4343he::Trigger::FreeRunning;
    } else if (params.trigger == TriggerMode::SoftwareHandshake) {
        vopt.trigger = varex4343he::Trigger::Software;
    } else {
        vopt.trigger = varex4343he::Trigger::External;
    }

    const auto corrRes = impl_->detector->setCorrections(
        {params.enableOffsetCorr, params.enableGainCorr, params.enableDefectCorr}).get();
    if (!corrRes) {
        return CommandResult::failed(mapVarexError(corrRes), req.commandId);
    }

    const auto cfgRes = impl_->detector->configure(vopt).get();
    if (!cfgRes) {
        return CommandResult::rejected(mapVarexError(cfgRes), req.commandId);
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->activeCfg = params;
    impl_->lastFreshAt = SteadyClock::now();
    impl_->corrState.rawUncorrected =
        !params.enableOffsetCorr && !params.enableGainCorr && !params.enableDefectCorr;
    impl_->corrState.hardwareOffset = params.enableOffsetCorr;
    impl_->corrState.hardwareGain = params.enableGainCorr;
    impl_->corrState.hardwareDefect = params.enableDefectCorr;
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::prepare(const CommandRequest &req) {
    const auto snap = snapshot();
    if (snap.connection != ConnectionState::Connected ||
        snap.quality != DataQuality::Fresh) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "D4343", "prepare",
                            "4343HE 未连接或状态已过期"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::start(std::uint64_t acquisitionEpoch,
                                       const CommandRequest &req) {
    TriggerMode trigMode = TriggerMode::FreeRunning;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->currentEpoch = acquisitionEpoch;
        ++impl_->contextRevision;
        impl_->activeRunId = req.runId;
        impl_->activePair = req.lease.pair;
        impl_->pendingHwTriggers.clear();
        impl_->externalTrigFrames.clear();
        trigMode = impl_->activeCfg.trigger;
    }
    // In simulated ExternalHardware trigger mode, frames are synthesized strictly
    // when onHardwareTrigger pulses arrive so trigger count == received frames!
    if (!impl_->opts.useRealHardware &&
        trigMode == TriggerMode::ExternalHardware) {
        return CommandResult::success(req.commandId);
    }
    const auto res = impl_->detector->start().get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res), req.commandId);
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lastFreshAt = SteadyClock::now();
    }
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::softwareTrigger(const CommandRequest &req) {
    const auto res = impl_->detector->trigger().get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res), req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::onHardwareTrigger(std::uint64_t triggerId,
                                                   double encoderAngleDeg,
                                                   double szMm,
                                                   double dzMm) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->currentEpoch == 0) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "D4343", "onHardwareTrigger",
                            "探测器未处于有效采集代次"));
    }
    if (!impl_->opts.useRealHardware &&
        impl_->activeCfg.trigger == TriggerMode::ExternalHardware) {
        if (impl_->opts.simLoseFrame && triggerId == 2) {
            return CommandResult::success(); // Simulated dropped hardware frame
        }
        if (impl_->externalTrigFrames.size() >= impl_->activeCfg.maxQueueItems) {
            if (impl_->activeCfg.policy == QueuePolicy::LatestPreview) {
                impl_->externalTrigFrames.pop_front();
            } else {
                return CommandResult::failed(
                    ErrorInfo::make(ErrorCategory::Storage, "D4343", "onHardwareTrigger",
                                    "4343HE 外部触发无损队列溢出"));
            }
        }
        ImageFrame frame;
        frame.identity.runId = impl_->activeRunId;
        frame.identity.pairId = impl_->activePair;
        frame.identity.detectorId = DetectorId::D4343;
        frame.identity.acquisitionEpoch = impl_->currentEpoch;
        frame.identity.sequence = triggerId;
        frame.identity.deviceHardwareSequence = triggerId;
        frame.width = 256;
        frame.height = 256;
        frame.strideBytes = 256 * sizeof(std::uint16_t);
        frame.validBits = 16;
        frame.timing.hostMonotonic = SteadyClock::now();
        frame.timing.hostUtc = SystemClock::now();
        frame.timing.origin = TimestampOrigin::HostReceiptOnly;
        frame.association.triggerId = triggerId;
        frame.association.actualAngleDeg = encoderAngleDeg;
        frame.association.actualSzMm = szMm;
        frame.association.actualDzMm = dzMm;
        frame.association.kind = AssociationKind::HardwareTriggerId;
        frame.association.trusted = true;
        frame.corrections = impl_->corrState;
        frame.pixels = makePhantomFrame(frame.width, frame.height, impl_->simKv,
                                        impl_->simMicroAmp, encoderAngleDeg, triggerId);
        impl_->externalTrigFrames.push_back(std::move(frame));
        return CommandResult::success();
    }
    impl_->pendingHwTriggers.push_back({triggerId, encoderAngleDeg, szMm, dzMm});
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::stop(std::uint64_t commandId) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->currentEpoch = 0;
    }
    const auto res = impl_->detector->stop().get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res), commandId);
    }
    return CommandResult::success(commandId);
}

std::optional<ImageFrame> VarexD4343Adapter::pollFrame(std::chrono::milliseconds timeout) {
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (!impl_->externalTrigFrames.empty()) {
            ImageFrame front = std::move(impl_->externalTrigFrames.front());
            impl_->externalTrigFrames.pop_front();
            return front;
        }
    }
    const auto vframe = impl_->detector->waitFrame(timeout);
    if (!vframe.has_value()) {
        return std::nullopt;
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lastFreshAt = SteadyClock::now();
    if (impl_->currentEpoch == 0) {
        // Late frame arriving after stop/switch: discard via epoch barrier (T05)!
        return std::nullopt;
    }
    ImageFrame out;
    out.identity.runId = impl_->activeRunId;
    out.identity.pairId = impl_->activePair;
    out.identity.detectorId = DetectorId::D4343;
    out.identity.acquisitionEpoch = impl_->currentEpoch;
    out.identity.sequence = vframe->sequence;
    out.identity.deviceHardwareSequence = vframe->sequence;
    out.width = vframe->width;
    out.height = vframe->height;
    out.strideBytes = vframe->strideBytes;
    out.validBits = vframe->validBits;
    out.timing.hostMonotonic = SteadyClock::now();
    out.timing.hostUtc = vframe->receivedAt;
    out.timing.origin = TimestampOrigin::HostReceiptOnly;
    out.corrections = impl_->corrState;

    if (!impl_->opts.useRealHardware && impl_->opts.simSynthesizePhantom &&
        vframe->width > 0 && vframe->height > 0) {
        const int w = std::clamp(std::max(vframe->width, 320), 64, 384);
        const int h = std::clamp(std::max(vframe->height, 240), 64, 384);
        out.width = w;
        out.height = h;
        out.strideBytes = static_cast<std::size_t>(w) * sizeof(std::uint16_t);
        out.pixels = impl_->simCalibratedExposureModel
            ? std::make_shared<const std::vector<std::uint16_t>>(aeos::simulateProjection(
                w,h,impl_->simKv,impl_->simMicroAmp,impl_->simAngleDeg,vframe->sequence))
            : makePhantomFrame(w, h, impl_->simKv, impl_->simMicroAmp,
                               impl_->simAngleDeg, vframe->sequence);
    } else {
        out.pixels = vframe->pixels;
    }

    if (!impl_->pendingHwTriggers.empty()) {
        const auto trig = impl_->pendingHwTriggers.front();
        impl_->pendingHwTriggers.pop_front();
        out.association.triggerId = trig.triggerId;
        out.association.actualAngleDeg = trig.angleDeg;
        out.association.actualSzMm = trig.szMm;
        out.association.actualDzMm = trig.dzMm;
        // 4343HE VCP SDK does not report hardware trigger IDs per frame: FIFO
        // pairing on real hardware cannot claim VerifiedEncoderSequence / trusted=true.
        if (impl_->opts.useRealHardware) {
            out.association.kind = AssociationKind::BestEffortOrder;
            out.association.trusted = false;
        } else {
            out.association.kind = AssociationKind::VerifiedEncoderSequence;
            out.association.trusted = true;
        }
    }
    return out;
}

std::optional<LineBlock> VarexD4343Adapter::pollLineBlock(std::chrono::milliseconds) {
    return std::nullopt; // Area detector never pretends to be a line detector (Section 6.3)
}

CommandResult VarexD4343Adapter::runInternalCalibration(bool gainCalibration,
                                                        int frameCount,
                                                        const CommandRequest &req) {
    varex4343he::CalibrationOptions cal;
    cal.kind = gainCalibration ? varex4343he::CalibrationKind::Gain
                               : varex4343he::CalibrationKind::Offset;
    cal.frames = std::max(1, frameCount);
    const auto res = impl_->detector->calibrate(cal).get();
    if (!res) return CommandResult::failed(mapVarexError(res), req.commandId);
    return CommandResult::accepted(req.commandId);
}

CommandResult VarexD4343Adapter::confirmCalibrationXRay(bool xrayOn) {
    const auto res = impl_->detector->confirmXRay(xrayOn).get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    return CommandResult::success();
}

void VarexD4343Adapter::setSimulatedPhantomContext(double kv, double microAmp,
                                                 double angleDeg, bool calibratedExposureModel) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->simKv = kv;
    impl_->simMicroAmp = microAmp;
    impl_->simAngleDeg = angleDeg;
    impl_->simCalibratedExposureModel = calibratedExposureModel && !impl_->opts.useRealHardware;
}

void VarexD4343Adapter::setSimulateStaleSnapshot(bool stale) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->staleOverride = stale;
}

void VarexD4343Adapter::setSimLoseFrameForTest(bool lose) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->opts.simLoseFrame = lose;
}

std::size_t VarexD4343Adapter::currentQueuedBytes() const {
    const auto raw = impl_->detector->snapshot();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::size_t extBytes = 0;
    for (const auto &f : impl_->externalTrigFrames) {
        if (f.pixels) extBytes += f.pixels->size() * sizeof(std::uint16_t);
    }
    return raw.statistics.queuedBytes + extBytes;
}

CommandResult VarexD4343Adapter::setUnsupportedExposureTimeForTest(
    std::chrono::microseconds us) {
    varex4343he::AcquisitionOptions opt;
    opt.exposureTime = us;
    const auto res = impl_->detector->configure(opt).get();
    return CommandResult::rejected(mapVarexError(res));
}

} // namespace ct::acq
