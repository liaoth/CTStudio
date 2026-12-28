#include "VarexD4343Adapter.h"
#include "AutoExposure.h"

#include <varex4343he/Detector.h>

#include <algorithm>
#include <cmath>
#include <cwctype>
#include <deque>
#include <fstream>
#include <iomanip>
#include <mutex>
#include <sstream>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#endif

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
    std::string detail = res.message;
    if (res.code == varex4343he::ErrorCode::BufferOverflow)
        detail = (res.operation == "start" ? "SDK 缓冲区分配异常：" : "探测器接收缓存溢出：") + detail;
    else if (res.code == varex4343he::ErrorCode::FrameLost)
        detail = (detail.find("ring overrun") != std::string::npos ||
                  detail.find("overwritten") != std::string::npos ?
                  "SDK 环形缓冲区溢出：" : "采集帧不连续：") + detail;
    else if (res.code == varex4343he::ErrorCode::Disconnected)
        detail = "探测器通信中断：" + detail;
    else if (res.code == varex4343he::ErrorCode::SdkError)
        detail = "探测器 SDK 故障 (" + std::to_string(res.nativeCode) + ")：" + detail;
    return ErrorInfo::make(cat, "D4343", res.operation, detail,
                           res.nativeCode, field);
}

DetectorCalibrationStage mapCalibrationStage(varex4343he::CalibrationStage stage) noexcept {
    switch (stage) {
    case varex4343he::CalibrationStage::Idle: return DetectorCalibrationStage::Idle;
    case varex4343he::CalibrationStage::Preparing: return DetectorCalibrationStage::Preparing;
    case varex4343he::CalibrationStage::AwaitingXRayOn: return DetectorCalibrationStage::AwaitingXRayOn;
    case varex4343he::CalibrationStage::FlatField: return DetectorCalibrationStage::FlatField;
    case varex4343he::CalibrationStage::AwaitingXRayOff: return DetectorCalibrationStage::AwaitingXRayOff;
    case varex4343he::CalibrationStage::DarkField: return DetectorCalibrationStage::DarkField;
    case varex4343he::CalibrationStage::Completed: return DetectorCalibrationStage::Completed;
    case varex4343he::CalibrationStage::Canceled: return DetectorCalibrationStage::Canceled;
    case varex4343he::CalibrationStage::Failed: return DetectorCalibrationStage::Failed;
    }
    return DetectorCalibrationStage::Idle;
}

varex4343he::TemplateKind mapTemplateKind(DetectorTemplateKind kind) noexcept {
    switch (kind) {
    case DetectorTemplateKind::Offset: return varex4343he::TemplateKind::Offset;
    case DetectorTemplateKind::Gain: return varex4343he::TemplateKind::Gain;
    case DetectorTemplateKind::Defect: return varex4343he::TemplateKind::Defect;
    }
    return varex4343he::TemplateKind::Offset;
}

bool checkVcpAnsiPath(const std::filesystem::path &path, std::size_t maxBytes = 255) {
#ifdef _WIN32
    if (path.empty()) return false;
    std::error_code ec;
    const auto wide = std::filesystem::absolute(path, ec).wstring();
    if (ec || wide.empty()) return false;
    const UINT cp = GetACP();
    BOOL loss = FALSE;
    const int needed = WideCharToMultiByte(
        cp, cp == CP_UTF8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS,
        wide.c_str(), -1, nullptr, 0, nullptr, cp == CP_UTF8 ? nullptr : &loss);
    return needed > 0 && !loss && static_cast<std::size_t>(needed) <= maxBytes;
#else
    return !path.empty() && path.string().size() < maxBytes;
#endif
}

bool isReparsePointPath(const std::filesystem::path &path) {
#ifdef _WIN32
    const DWORD attrs = GetFileAttributesW(path.c_str());
    return attrs != INVALID_FILE_ATTRIBUTES && (attrs & FILE_ATTRIBUTE_REPARSE_POINT) != 0;
#else
    std::error_code ec;
    return std::filesystem::is_symlink(path, ec);
#endif
}

bool pathsOverlap(const std::filesystem::path &a, const std::filesystem::path &b) {
    auto fold = [](const std::filesystem::path &p) {
        std::error_code ec;
        auto norm = std::filesystem::weakly_canonical(p, ec);
        auto value = (ec ? p : norm).lexically_normal().generic_wstring();
        std::transform(value.begin(), value.end(), value.begin(),
                       [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
        while (value.size() > 3 && value.back() == L'/') value.pop_back();
        return value;
    };
    const auto fa = fold(a);
    const auto fb = fold(b);
    if (fa.empty() || fb.empty()) return false;
    auto within = [](const std::wstring &child, const std::wstring &parent) {
        return child == parent ||
               child.starts_with(parent.back() == L'/' ? parent : parent + L'/');
    };
    return within(fa, fb) || within(fb, fa);
}

bool isPeX64Binary(const std::filesystem::path &dllPath, std::string &detail) {
    std::ifstream in(dllPath, std::ios::binary);
    if (!in) {
        detail = "无法读取 DLL 文件头";
        return false;
    }
    std::uint8_t dos[64]{};
    in.read(reinterpret_cast<char *>(dos), sizeof(dos));
    if (!in || dos[0] != 'M' || dos[1] != 'Z') {
        detail = "不是有效的 Windows PE/DLL 文件";
        return false;
    }
    const std::uint32_t peOffset =
        static_cast<std::uint32_t>(dos[60]) |
        (static_cast<std::uint32_t>(dos[61]) << 8) |
        (static_cast<std::uint32_t>(dos[62]) << 16) |
        (static_cast<std::uint32_t>(dos[63]) << 24);
    in.seekg(static_cast<std::streamoff>(peOffset), std::ios::beg);
    std::uint8_t pe[6]{};
    in.read(reinterpret_cast<char *>(pe), sizeof(pe));
    if (!in || pe[0] != 'P' || pe[1] != 'E' || pe[2] != 0 || pe[3] != 0) {
        detail = "PE 签名无效";
        return false;
    }
    const std::uint16_t machine =
        static_cast<std::uint16_t>(pe[4]) |
        (static_cast<std::uint16_t>(pe[5]) << 8);
    if (machine != 0x8664u) {
        detail = "DLL 架构非 x64（检测到 32 位或其他架构，与 x64 CTStudio 不兼容）";
        return false;
    }
    detail = "PE x64 校验通过";
    return true;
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
    std::shared_ptr<varex4343he::Detector> detector;
    std::function<void()> stopHookForTest;

    mutable std::mutex mutex;
    DetectorConfigureParams activeCfg;
    std::wstring imageFolder;
    DetectorImageSource image;
    DetectorImageProfile frozen;
    void loadImage(const std::string &serial) {
        auto key=std::string(opts.useRealHardware?"D4343/":"SIM/D4343/")+
            (opts.useRealHardware&&!serial.empty()?serial:opts.expectedSerial);
        if(key!=image.key) image={};
        image.key=key;
        image.loaded=image.profile.load(imageFolder,key);
    }
    void prepareImage(ImageFrame &f) {
        image.width=f.width; image.height=f.height;
        if(f.strideBytes!=size_t(f.width)*2 && f.pixels){
            auto full=DetectorImageProfile{}.resolve(f.width,f.height).extract(*f.pixels,f.strideBytes/2);
            f.pixels=std::make_shared<const std::vector<std::uint16_t>>(std::move(full));
            f.strideBytes=size_t(f.width)*2;
        }
        image.pixels=f.pixels;
        f.imageMap=frozen.resolve(f.width,f.height);
    }
    CorrectionState corrState{false, true, true, true, false, false};
    std::uint64_t currentEpoch = 0;
    std::uint64_t contextRevision = 0;
    std::string activeRunId;
    PairId activePair = PairId::P300_AREA;
    bool staleOverride = false;
    bool lastCalIsGain = false;
    bool connectInFlight = false;
    SteadyClock::time_point lastFreshAt{};

    double simKv = 120.0;
    double simMicroAmp = 150.0;
    double simAngleDeg = 0.0;
    bool simCalibratedExposureModel = false;
    std::deque<PendingTrigger> pendingHwTriggers;
    std::deque<ImageFrame> externalTrigFrames;

    explicit Impl(D4343AdapterOptions options) : opts(std::move(options)) {
        detector = makeDetectorFor(opts);
    }

    static std::shared_ptr<varex4343he::Detector> makeDetectorFor(
        const D4343AdapterOptions &options) {
        if (options.useRealHardware) {
            return std::make_shared<varex4343he::Detector>(
                varex4343he::makeVcpBackend());
        }
        varex4343he::SimulatedOptions sim{};
        sim.failConnect = options.simFailConnect;
        sim.disconnectAfterFrames = options.simDisconnectAfterFrames;
        sim.loseFrame = options.simLoseFrame;
        sim.stallFrames = options.simStallFrames;
        return std::make_shared<varex4343he::Detector>(
            varex4343he::makeSimulatedBackend(sim));
    }

    std::shared_ptr<varex4343he::Detector> currentDetector() const {
        std::lock_guard<std::mutex> lock(mutex);
        return detector;
    }

    void syncActiveConfigFromDeviceInfo(const varex4343he::DeviceInfo &dev, bool resetDefaults) {
        activeCfg.modeId = dev.selectedMode;
        for (const auto &m : dev.modes) {
            if (m.id == dev.selectedMode) {
                double rate = activeCfg.rateHz;
                if (resetDefaults && m.nominalFrameRate > 0.0) {
                    rate = m.nominalFrameRate;
                }
                if (m.maximumFrameRate > 0.0 && rate > m.maximumFrameRate) {
                    rate = m.maximumFrameRate;
                }
                if (rate <= 0.0) {
                    rate = m.nominalFrameRate > 0.0
                               ? m.nominalFrameRate
                               : (m.maximumFrameRate > 0.0 ? m.maximumFrameRate : 1.0);
                }
                activeCfg.rateHz = rate;
                if (!m.triggers.empty()) {
                    const auto toVarexTrig = [](TriggerMode t) {
                        if (t == TriggerMode::SoftwareHandshake) return varex4343he::Trigger::Software;
                        if (t == TriggerMode::ExternalHardware) return varex4343he::Trigger::External;
                        return varex4343he::Trigger::FreeRunning;
                    };
                    const bool currentSupported =
                        !resetDefaults &&
                        std::find(m.triggers.begin(), m.triggers.end(),
                                  toVarexTrig(activeCfg.trigger)) != m.triggers.end();
                    if (!currentSupported) {
                        const auto first = m.triggers.front();
                        if (first == varex4343he::Trigger::FreeRunning)
                            activeCfg.trigger = TriggerMode::FreeRunning;
                        else if (first == varex4343he::Trigger::Software)
                            activeCfg.trigger = TriggerMode::SoftwareHandshake;
                        else if (first == varex4343he::Trigger::External)
                            activeCfg.trigger = TriggerMode::ExternalHardware;
                    }
                }
                break;
            }
        }
        if (resetDefaults && opts.useRealHardware) {
            // Do not force Gain/Defect hardware corrections ON before field calibration is verified.
            activeCfg.enableOffsetCorr = false;
            activeCfg.enableGainCorr = false;
            activeCfg.enableDefectCorr = false;
            corrState.rawUncorrected = true;
            corrState.hardwareOffset = false;
            corrState.hardwareGain = false;
            corrState.hardwareDefect = false;
        }
    }
};

VarexD4343Adapter::VarexD4343Adapter(D4343AdapterOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

VarexD4343Adapter::~VarexD4343Adapter() {
    if (impl_) {
        if (auto det = impl_->currentDetector()) {
            (void)det->stop();
            (void)det->disconnect();
        }
    }
}

void VarexD4343Adapter::setImageFolder(std::wstring folder) {
    std::lock_guard lock(impl_->mutex);
    impl_->imageFolder=std::move(folder);
    impl_->loadImage(impl_->detector->snapshot().device.identity);
}

DetectorImageSource VarexD4343Adapter::imageSource() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->image;
}

bool VarexD4343Adapter::saveImageProfile(const std::string &key,const DetectorImageProfile &profile) {
    std::lock_guard lock(impl_->mutex);
    if(key!=impl_->image.key || impl_->currentEpoch || impl_->connectInFlight ||
        !profile.save(impl_->imageFolder,key)) return false;
    impl_->image.profile=profile;
    impl_->image.loaded=true;
    ++impl_->contextRevision;
    return true;
}

std::optional<DetectorImageMap> VarexD4343Adapter::resolveImageMap(int width, int height) const {
    std::lock_guard lock(impl_->mutex);
    if (!impl_->image.loaded || width <= 0 || height <= 0) return std::nullopt;
    const auto map = impl_->image.profile.resolve(width, height);
    return map.valid() ? std::optional<DetectorImageMap>(map) : std::nullopt;
}

DetectorSnapshot VarexD4343Adapter::snapshot() const {
    auto det = impl_->currentDetector();
    const auto raw = det->snapshot();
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
        impl_->lastFreshAt = SteadyClock::now();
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
    snap.description = raw.device.description;
    snap.selectedModeId = raw.device.selectedMode;
    snap.calibrationInfo.available = raw.device.calibration.available;
    snap.calibrationInfo.nativeCode = raw.device.calibration.nativeCode;
    snap.calibrationInfo.offsetMedian = raw.device.calibration.offsetMedian;
    snap.calibrationInfo.gainMedian = raw.device.calibration.gainMedian;
    snap.calibrationInfo.vendorTimestamp = raw.device.calibration.vendorTimestamp;
    snap.calibrationProgress.stage = mapCalibrationStage(raw.calibration.stage);
    snap.calibrationProgress.completedFrames = raw.calibration.completedFrames;
    snap.calibrationProgress.totalFrames = raw.calibration.totalFrames;
    snap.calibrationProgress.isGainCalibration = impl_->lastCalIsGain;
    snap.supportsTemplateManagement = true;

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
        cap.analogGain = m.analogGain;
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
    snap.lastFrameSequence = raw.statistics.lastSequence;
    snap.peakQueuedItems = raw.statistics.peakQueuedFrames;
    snap.recordingFifo = raw.statistics.recording;
    snap.queuedItems = raw.statistics.queuedFrames + impl_->externalTrigFrames.size();
    snap.queuedBytes = raw.statistics.queuedBytes;
    snap.lastError = mapVarexError(raw.lastError);
    return snap;
}

CommandResult VarexD4343Adapter::connect() {
    std::shared_ptr<varex4343he::Detector> det;
    varex4343he::ConnectionOptions conn;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->connectInFlight) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::Busy, "D4343", "connect",
                "Varex 4343HE 正在连接中，请稍候"));
        }
        impl_->connectInFlight = true;
        ++impl_->contextRevision;
        det = impl_->detector;
        conn.sdkDirectory = impl_->opts.sdkDirectory;
        conn.configurationDirectory = impl_->opts.configDirectory;
        conn.workingDirectory = impl_->opts.workDirectory;
        conn.timeout = std::chrono::milliseconds(
            std::clamp(impl_->opts.connectTimeoutMs, 1000, 300000));
    }
    struct ConnectGuard {
        std::mutex &m;
        bool &flag;
        ~ConnectGuard() {
            std::lock_guard<std::mutex> lk(m);
            flag = false;
        }
    } guard{impl_->mutex, impl_->connectInFlight};
    const auto res = det->connect(conn).get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res));
    }
    const auto raw = det->snapshot();
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lastFreshAt = SteadyClock::now();
        impl_->syncActiveConfigFromDeviceInfo(raw.device, true);
        impl_->loadImage(raw.device.identity);
        ++impl_->contextRevision;
    }
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::disconnect() {
    std::shared_ptr<varex4343he::Detector> det;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        ++impl_->contextRevision;
        impl_->currentEpoch = 0;
        impl_->pendingHwTriggers.clear();
        impl_->externalTrigFrames.clear();
        det = impl_->detector;
    }
    const auto res = det->disconnect().get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::configure(const DetectorConfigureParams &params,
                                           const CommandRequest &req) {
    std::shared_ptr<varex4343he::Detector> det;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        // Reject a broken profile before any source-on request, including AEOS preparation.
        if (!impl_->image.loaded)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage, "D4343", "configure",
                "探测器图像配置损坏，请在设置中恢复默认并重新应用"), req.commandId);
        ++impl_->contextRevision;
        det = impl_->detector;
    }
    varex4343he::AcquisitionOptions vopt;
    vopt.mode = params.modeId;
    vopt.frameRate = params.rateHz;
    vopt.frameCount = params.targetCount;
    const int dynamicTimeoutMs = std::max(
        15000,
        static_cast<int>(std::ceil(3000.0 / std::max(0.05, params.rateHz))) + 5000);
    vopt.frameTimeout = std::chrono::milliseconds(dynamicTimeoutMs);
    vopt.queueFrames = std::max<std::size_t>(4, params.maxQueueItems);
    std::uint64_t requiredBytes = std::max<std::uint64_t>(16ULL * 1024ULL * 1024ULL, params.maxQueueBytes);
    const auto rawSnap = det->snapshot();
    constexpr std::uint64_t kMaxBudgetBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;
    for (const auto &m : rawSnap.device.modes) {
        if (m.id == params.modeId && m.width > 0 && m.height > 0) {
            const std::uint64_t frameBytes =
                static_cast<std::uint64_t>(m.width) * static_cast<std::uint64_t>(m.height) * 2ULL;
            if (params.areaReceiveQueue) {
                vopt.queueFrames = areaReceiveFrames(m.width, m.height);
                requiredBytes = areaReceiveBytes;
                vopt.sdkRingBytes = std::min<std::uint64_t>(areaReceiveBytes,
                    std::max<std::uint64_t>(256ULL << 20, frameBytes * 4));
                vopt.switchablePreview = !params.targetCount && params.policy == QueuePolicy::LatestPreview;
                vopt.recoverReceiveOverflow = true;
            } else if (params.targetCount > 0) {
                const std::uint64_t exactNeeded =
                    (params.targetCount <= kMaxBudgetBytes / std::max<std::uint64_t>(1ULL, frameBytes))
                        ? (frameBytes * params.targetCount)
                        : kMaxBudgetBytes + 1ULL;
                if (exactNeeded <= kMaxBudgetBytes) {
                    requiredBytes = std::max(requiredBytes, exactNeeded);
                } else {
                    const std::uint64_t ringFrames =
                        std::max<std::uint64_t>(8ULL, static_cast<std::uint64_t>(params.maxQueueItems) + 2ULL);
                    const std::uint64_t ringBytes =
                        std::min<std::uint64_t>(kMaxBudgetBytes, frameBytes * ringFrames);
                    requiredBytes = std::max(requiredBytes, ringBytes);
                }
            } else {
                const std::uint64_t ringBytes =
                    std::min<std::uint64_t>(kMaxBudgetBytes, frameBytes * 4ULL);
                requiredBytes = std::max(requiredBytes, ringBytes);
            }
            break;
        }
    }
    if (params.areaReceiveQueue && (!vopt.queueFrames || !vopt.sdkRingBytes))
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument, "D4343",
            "configure", "图像尺寸未知或单帧超过 1 GiB 接收限制"), req.commandId);
    vopt.queueBytes = static_cast<std::size_t>(requiredBytes);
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

    const auto cfgRes = det->configure(vopt).get();
    if (!cfgRes) {
        return CommandResult::rejected(mapVarexError(cfgRes), req.commandId);
    }

    const auto corrRes = det->setCorrections(
        {params.enableOffsetCorr, params.enableGainCorr, params.enableDefectCorr}).get();
    if (!corrRes) {
        // Hardware mode/rate/trigger already switched; keep adapter activeCfg aligned so UI/AEOS stay consistent.
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->activeCfg.modeId = params.modeId;
        impl_->activeCfg.rateHz = params.rateHz;
        impl_->activeCfg.trigger = params.trigger;
        impl_->activeCfg.targetCount = params.targetCount;
        impl_->activeCfg.policy = params.policy;
        impl_->lastFreshAt = SteadyClock::now();
        ++impl_->contextRevision;
        return CommandResult::failed(mapVarexError(corrRes), req.commandId);
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->activeCfg = params;
    if (params.areaReceiveQueue) {
        impl_->activeCfg.maxQueueItems = vopt.queueFrames;
        impl_->activeCfg.maxQueueBytes = vopt.queueBytes;
    }
    impl_->lastFreshAt = SteadyClock::now();
    impl_->corrState.rawUncorrected =
        !params.enableOffsetCorr && !params.enableGainCorr && !params.enableDefectCorr;
    impl_->corrState.hardwareOffset = params.enableOffsetCorr;
    impl_->corrState.hardwareGain = params.enableGainCorr;
    impl_->corrState.hardwareDefect = params.enableDefectCorr;
    ++impl_->contextRevision;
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
    bool realHw = false;
    std::shared_ptr<varex4343he::Detector> det;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if(!impl_->image.loaded)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Storage,"D4343","image",
                "探测器图像配置损坏，请在设置中恢复默认并重新应用"),req.commandId);
        impl_->frozen=impl_->image.profile;
        impl_->currentEpoch = acquisitionEpoch;
        ++impl_->contextRevision;
        impl_->activeRunId = req.runId;
        impl_->activePair = req.lease.pair;
        impl_->pendingHwTriggers.clear();
        impl_->externalTrigFrames.clear();
        trigMode = impl_->activeCfg.trigger;
        realHw = impl_->opts.useRealHardware;
        det = impl_->detector;
    }
    // In simulated ExternalHardware trigger mode, frames are synthesized strictly
    // when onHardwareTrigger pulses arrive so trigger count == received frames!
    if (!realHw && trigMode == TriggerMode::ExternalHardware) {
        return CommandResult::success(req.commandId);
    }
    const auto res = det->start().get();
    if (!res) {
        std::lock_guard lock(impl_->mutex);
        impl_->currentEpoch=0;
        return CommandResult::failed(mapVarexError(res), req.commandId);
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lastFreshAt = SteadyClock::now();
    }
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::softwareTrigger(const CommandRequest &req) {
    auto det = impl_->currentDetector();
    const auto res = det->trigger().get();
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

std::uint64_t VarexD4343Adapter::setLiveRecording(std::uint64_t epoch, bool enabled) {
    std::lock_guard lock(impl_->mutex);
    if (!epoch || epoch != impl_->currentEpoch) return 0;
    return impl_->detector->setLiveRecording(enabled);
}

CommandResult VarexD4343Adapter::stop(std::uint64_t commandId) {
    std::shared_ptr<varex4343he::Detector> det;
    std::function<void()> stopHook;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->currentEpoch = 0;
        det = impl_->detector;
        stopHook = impl_->stopHookForTest;
    }
    if (stopHook) {
        stopHook();
    }
    const auto res = det->stop().get();
    if (!res) {
        return CommandResult::failed(mapVarexError(res), commandId);
    }
    return CommandResult::success(commandId);
}

static std::optional<ImageFrame> outputImage(ImageFrame f) {
    const auto &m=f.imageMap;
    if(!f.pixels || !m.valid() || f.pixels->size()<size_t(m.rawW)*m.rawH)return {};
    if(!m.identity() || f.strideBytes!=size_t(f.width)*2) {
        auto pixels=m.extract(*f.pixels,f.strideBytes/2);
        if(pixels.empty())return {};
        f.previewSource=f.pixels;
        f.pixels=std::make_shared<const std::vector<std::uint16_t>>(std::move(pixels));
        f.width=m.w;f.height=m.h;f.strideBytes=size_t(m.w)*2;
    }
    return f;
}

std::optional<ImageFrame> VarexD4343Adapter::pollFrame(std::chrono::milliseconds timeout) {
    std::shared_ptr<varex4343he::Detector> det;
    {
        std::unique_lock<std::mutex> lock(impl_->mutex);
        if (!impl_->externalTrigFrames.empty()) {
            ImageFrame front = std::move(impl_->externalTrigFrames.front());
            impl_->externalTrigFrames.pop_front();
            impl_->prepareImage(front);
            lock.unlock();
            return outputImage(std::move(front));
        }
        det = impl_->detector;
    }
    const auto vframe = det->waitFrame(timeout);
    if (!vframe.has_value()) {
        return std::nullopt;
    }

    std::unique_lock<std::mutex> lock(impl_->mutex);
    impl_->lastFreshAt = SteadyClock::now();
    // Discard late frames after stop/switch. Simulate a gap on demand during free run.
    if (!impl_->currentEpoch || (!impl_->opts.useRealHardware && impl_->opts.simLoseFrame &&
        impl_->activeCfg.trigger == TriggerMode::FreeRunning && vframe->sequence == 2))
        return std::nullopt;
    ImageFrame out;
    out.identity.runId = impl_->activeRunId;
    out.identity.pairId = impl_->activePair;
    out.identity.detectorId = DetectorId::D4343;
    out.identity.acquisitionEpoch = impl_->currentEpoch;
    out.identity.sequence = vframe->sequence;
    out.recordingOverflowAfter = vframe->recordingOverflowAfter;
    out.identity.deviceHardwareSequence = vframe->sequence;
    out.width = vframe->width;
    out.height = vframe->height;
    out.strideBytes = vframe->strideBytes;
    out.validBits = vframe->validBits;
    out.timing.hostMonotonic = vframe->receivedMonotonic;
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
    impl_->prepareImage(out);
    lock.unlock();
    return outputImage(std::move(out));
}

std::optional<LineBlock> VarexD4343Adapter::pollLineBlock(std::chrono::milliseconds) {
    return std::nullopt; // Area detector never pretends to be a line detector (Section 6.3)
}

CommandResult VarexD4343Adapter::runInternalCalibration(bool gainCalibration,
                                                        int frameCount,
                                                        const CommandRequest &req) {
    auto det = impl_->currentDetector();
    varex4343he::CalibrationOptions cal;
    cal.kind = gainCalibration ? varex4343he::CalibrationKind::Gain
                               : varex4343he::CalibrationKind::Offset;
    cal.frames = std::max(1, frameCount);
    cal.stageTimeout = std::chrono::seconds(300);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->lastCalIsGain = gainCalibration;
    }
    const auto res = det->calibrate(cal).get();
    if (!res) return CommandResult::failed(mapVarexError(res), req.commandId);
    return CommandResult::accepted(req.commandId);
}

CommandResult VarexD4343Adapter::confirmCalibrationXRay(bool xrayOn) {
    auto det = impl_->currentDetector();
    const auto res = det->confirmXRay(xrayOn).get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::query() {
    auto det = impl_->currentDetector();
    const auto res = det->query().get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    const auto raw = det->snapshot();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const int prevMode = impl_->activeCfg.modeId;
    const double prevRate = impl_->activeCfg.rateHz;
    const auto prevTrig = impl_->activeCfg.trigger;
    impl_->lastFreshAt = SteadyClock::now();
    impl_->syncActiveConfigFromDeviceInfo(raw.device, false);
    if (impl_->activeCfg.modeId != prevMode ||
        std::abs(impl_->activeCfg.rateHz - prevRate) > 1e-6 ||
        impl_->activeCfg.trigger != prevTrig) {
        ++impl_->contextRevision;
    }
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::setCorrections(bool offset, bool gain, bool defect,
                                                const CommandRequest &req) {
    auto det = impl_->currentDetector();
    const auto res = det->setCorrections({offset, gain, defect}).get();
    if (!res) return CommandResult::failed(mapVarexError(res), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->activeCfg.enableOffsetCorr = offset;
    impl_->activeCfg.enableGainCorr = gain;
    impl_->activeCfg.enableDefectCorr = defect;
    impl_->corrState.rawUncorrected = !offset && !gain && !defect;
    impl_->corrState.hardwareOffset = offset;
    impl_->corrState.hardwareGain = gain;
    impl_->corrState.hardwareDefect = defect;
    impl_->lastFreshAt = SteadyClock::now();
    ++impl_->contextRevision;
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::cancelCalibration() {
    auto det = impl_->currentDetector();
    const auto res = det->cancel().get();
    if (!res) return CommandResult::failed(mapVarexError(res));
    return CommandResult::success();
}

CommandResult VarexD4343Adapter::exportCalibrationTemplate(
    DetectorTemplateKind kind,
    const std::filesystem::path &packageDir,
    const CommandRequest &req) {
    auto det = impl_->currentDetector();
    const auto res = det->exportTemplate(mapTemplateKind(kind), packageDir).get();
    if (!res) return CommandResult::failed(mapVarexError(res), req.commandId);
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lastFreshAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult VarexD4343Adapter::importCalibrationTemplate(
    DetectorTemplateKind kind,
    const std::filesystem::path &packageDir,
    const CommandRequest &req) {
    auto det = impl_->currentDetector();
    const auto res = det->importTemplate(mapTemplateKind(kind), packageDir).get();
    if (!res) return CommandResult::failed(mapVarexError(res), req.commandId);
    (void)det->query().get();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->lastFreshAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

D4343AdapterOptions VarexD4343Adapter::options() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->opts;
}

CommandResult VarexD4343Adapter::updateOptions(const D4343AdapterOptions &options) {
    auto replacement = Impl::makeDetectorFor(options);
    std::shared_ptr<varex4343he::Detector> oldDet;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->connectInFlight ||
            (impl_->detector &&
             impl_->detector->snapshot().state != varex4343he::State::Disconnected)) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::NotReady, "D4343", "updateOptions",
                "请先断开 Varex 4343HE 连接后再修改后端或目录配置"));
        }
        if (impl_->currentEpoch != 0) {
            return CommandResult::rejected(ErrorInfo::make(
                ErrorCategory::Busy, "D4343", "updateOptions",
                "探测器存在活动采集代次，拒绝切换配置"));
        }
        oldDet = std::move(impl_->detector);
        impl_->opts = options;
        impl_->loadImage({});
        impl_->detector = std::move(replacement);
        impl_->activeCfg = DetectorConfigureParams{};
        if (options.useRealHardware) {
            impl_->activeCfg.enableOffsetCorr = false;
            impl_->activeCfg.enableGainCorr = false;
            impl_->activeCfg.enableDefectCorr = false;
            impl_->corrState = CorrectionState{true, false, false, false, false, false};
        } else {
            impl_->corrState = CorrectionState{false, true, true, true, false, false};
        }
        ++impl_->contextRevision;
        impl_->lastFreshAt = {};
        impl_->pendingHwTriggers.clear();
        impl_->externalTrigFrames.clear();
    }
    oldDet.reset();
    return CommandResult::success();
}

D4343DiagnosticReport VarexD4343Adapter::diagnoseOptions(const D4343AdapterOptions &options) {
    D4343DiagnosticReport rep;
#if defined(VAREX4343HE_HAS_VCP_BACKEND) && VAREX4343HE_HAS_VCP_BACKEND
    rep.vcpBackendCompiled = true;
#else
    rep.vcpBackendCompiled = false;
#endif
    rep.items.push_back({
        "VCP SDK Backend",
        rep.vcpBackendCompiled || !options.useRealHardware,
        !rep.vcpBackendCompiled && !options.useRealHardware,
        rep.vcpBackendCompiled
            ? "已使用厂商 VAREX_SDK_ROOT 头文件编译真实 VCP 后端"
            : "当前构建未指定 VAREX_SDK_ROOT，仅支持模拟后端（真实连接将返回 Unsupported）"
    });

    if (!options.useRealHardware) {
        rep.items.push_back({
            "Backend Mode",
            true,
            false,
            "当前为模拟模式（SimulatedBackend），无需物理网线或 VirtCp64.dll"
        });
        rep.ready = true;
        return rep;
    }

    bool allOk = rep.vcpBackendCompiled;
    std::error_code ec;

    // 1. SDK directory & VirtCp64.dll
    if (options.sdkDirectory.empty()) {
        rep.items.push_back({"SDK Directory", false, false, "未设置 SDK 目录（需包含 VirtCp64.dll）"});
        allOk = false;
    } else if (!std::filesystem::is_directory(options.sdkDirectory, ec)) {
        rep.items.push_back({"SDK Directory", false, false, "SDK 目录不存在或无法访问"});
        allOk = false;
    } else if (!checkVcpAnsiPath(options.sdkDirectory)) {
        rep.items.push_back({"SDK Directory", false, false, "SDK 目录路径超长或无法无损编码至 VCP ANSI 缓冲"});
        allOk = false;
    } else {
        const auto dll = options.sdkDirectory / L"VirtCp64.dll";
        if (!std::filesystem::is_regular_file(dll, ec)) {
            rep.items.push_back({"VirtCp64.dll", false, false, "SDK 目录缺少 VirtCp64.dll"});
            allOk = false;
        } else {
            std::string peDetail;
            const bool peOk = isPeX64Binary(dll, peDetail);
            rep.items.push_back({"VirtCp64.dll", peOk, false, peDetail});
            allOk &= peOk;
        }
    }

    // 2. Read-only configuration directory & HcpConfig.ini
    std::filesystem::path canonicalSource;
    if (options.configDirectory.empty()) {
        rep.items.push_back({"Config Directory", false, false, "未设置只读原始配置目录（需包含 HcpConfig.ini）"});
        allOk = false;
    } else if (!std::filesystem::is_directory(options.configDirectory, ec)) {
        rep.items.push_back({"Config Directory", false, false, "原始配置目录不存在或无法访问"});
        allOk = false;
    } else if (isReparsePointPath(options.configDirectory)) {
        rep.items.push_back({"Config Directory", false, false, "原始配置目录为符号链接/联接点，已被安全策略拒绝"});
        allOk = false;
    } else if (!std::filesystem::is_regular_file(options.configDirectory / L"HcpConfig.ini", ec)) {
        rep.items.push_back({"HcpConfig.ini", false, false, "原始配置目录缺少 HcpConfig.ini"});
        allOk = false;
    } else {
        canonicalSource = std::filesystem::canonical(options.configDirectory, ec);
        rep.items.push_back({"HcpConfig.ini", !ec, false, ec ? "无法规范化原始配置路径" : "检测到只读原始配置 HcpConfig.ini"});
        allOk &= !ec;
    }

    // 3. Writable isolated working copy directory
    if (options.workDirectory.empty()) {
        rep.items.push_back({"Working Directory", false, false, "未设置独立可写工作副本目录"});
        allOk = false;
    } else if (!checkVcpAnsiPath(options.workDirectory)) {
        rep.items.push_back({"Working Directory", false, false, "工作副本路径超长或无法无损编码至 VCP ANSI 缓冲"});
        allOk = false;
    } else if (!options.configDirectory.empty() && pathsOverlap(options.configDirectory, options.workDirectory)) {
        rep.items.push_back({"Working Directory", false, false, "工作副本目录不能与原始配置目录相同或互相嵌套"});
        allOk = false;
    } else if (std::filesystem::exists(options.workDirectory, ec) && isReparsePointPath(options.workDirectory)) {
        rep.items.push_back({"Working Directory", false, false, "工作副本目录为符号链接/联接点，已被安全策略拒绝"});
        allOk = false;
    } else if (std::filesystem::exists(options.workDirectory, ec) &&
               !std::filesystem::is_empty(options.workDirectory, ec)) {
        std::ifstream marker(options.workDirectory / L".varex-config-source");
        std::string existing;
        std::getline(marker, existing);
        const auto expectedU8 = canonicalSource.generic_u8string();
        const std::string expected(expectedU8.begin(), expectedU8.end());
        if (!marker || (!expected.empty() && existing != expected)) {
            rep.items.push_back({
                "Working Directory",
                false,
                false,
                "现有工作目录来源标记不匹配当前原始配置目录；请点击“自动生成新工作副本路径”"
            });
            allOk = false;
        } else {
            rep.items.push_back({"Working Directory", true, false, "已有工作副本来源标记与当前原始配置一致，可安全复用"});
        }
    } else {
        rep.items.push_back({"Working Directory", true, false, "空白或待创建目录，连接时将自动复制原始配置且不修改源目录"});
    }

    rep.ready = allOk;
    return rep;
}

std::filesystem::path VarexD4343Adapter::suggestedWorkingDirectory(
    const std::filesystem::path &baseRoot,
    const std::filesystem::path &configDir) {
    std::error_code ec;
    auto norm = std::filesystem::weakly_canonical(configDir, ec);
    const auto &ref = ec ? configDir : norm;
    auto leafW = ref.filename().wstring();
    if (leafW.empty() && ref.has_parent_path()) {
        leafW = ref.parent_path().filename().wstring();
    }
    std::string leaf;
    for (wchar_t ch : leafW) {
        if ((ch >= L'a' && ch <= L'z') || (ch >= L'A' && ch <= L'Z') ||
            (ch >= L'0' && ch <= L'9') || ch == L'-' || ch == L'_') {
            leaf.push_back(static_cast<char>(ch));
        }
    }
    if (leaf.empty()) leaf = "cfg";
    if (leaf.size() > 24) leaf.resize(24);

    auto key = ref.lexically_normal().generic_wstring();
    std::transform(key.begin(), key.end(), key.begin(),
                   [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
    std::uint64_t hash = 14695981039346656037ULL;
    for (wchar_t c : key) {
        hash ^= static_cast<std::uint64_t>(c);
        hash *= 1099511628211ULL;
    }
    std::ostringstream oss;
    oss << leaf << "_" << std::hex << std::setw(8) << std::setfill('0')
        << static_cast<std::uint32_t>(hash ^ (hash >> 32));
    return baseRoot / L"varex4343he-work" / oss.str();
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
    auto det = impl_->currentDetector();
    const auto raw = det->snapshot();
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::size_t extBytes = 0;
    for (const auto &f : impl_->externalTrigFrames) {
        if (f.pixels) extBytes += f.pixels->size() * sizeof(std::uint16_t);
    }
    return raw.statistics.queuedBytes + extBytes;
}

CommandResult VarexD4343Adapter::setUnsupportedExposureTimeForTest(
    std::chrono::microseconds us) {
    auto det = impl_->currentDetector();
    varex4343he::AcquisitionOptions opt;
    opt.exposureTime = us;
    const auto res = det->configure(opt).get();
    return CommandResult::rejected(mapVarexError(res));
}

void VarexD4343Adapter::setStopHookForTest(std::function<void()> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->stopHookForTest = std::move(hook);
}

} // namespace ct::acq
