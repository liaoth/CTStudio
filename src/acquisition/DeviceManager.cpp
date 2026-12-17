#include "DeviceManager.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <condition_variable>
#include <future>
#include <mutex>
#include <thread>
#include <vector>

namespace ct::acq {
namespace {
CommandResult manualBudget(CommandRequest &request,double distance,double speed) {
    if(!std::isfinite(distance) || !std::isfinite(speed) || speed<0.01)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","manualBudget","距离或速度无效"),request.commandId);
    const long double milliseconds=(std::abs(static_cast<long double>(distance))/speed+10.0L)*1000.0L;
    const auto available=std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::time_point::max()-SteadyClock::now()).count();
    if(milliseconds>static_cast<long double>(available)/2)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","manualBudget","运动时长超出可表示范围"),request.commandId);
    request.timeout=std::chrono::milliseconds(static_cast<std::int64_t>(std::ceil(milliseconds)));
    return CommandResult::success(request.commandId);
}
}

struct DeviceManager::Impl {
    HardwareSuite suite;
    CalibrationCatalog &catalog;
    AlarmAuditService &alarms;

    mutable std::mutex mutex;
    SystemState state = SystemState::Unconfigured;
    PairId activePair = PairId::P300_AREA;
    std::optional<PairId> pendingPair;
    std::uint64_t pairGen = 1;
    std::uint64_t switchEpoch = 0;
    std::uint64_t epochCounter = 0;
    std::atomic<std::uint64_t> cmdCounter{0};
    std::uint64_t nextLeaseId = 0;
    std::optional<DeviceLease> currentLease;
    std::uint64_t calibrationLeaseId = 0;
    DetectorId calibrationDetector = DetectorId::D4343;
    std::uint64_t manualXRayLeaseId = 0;
    SourceId manualXRaySource = SourceId::S300;
    bool manualXRayCoAttached = false;
    std::uint64_t directCoLeaseId = 0;
    std::string userId = "operator";
    UserRole role = UserRole::Operator;
    bool sessionLocked = false;
    std::function<void(const ErrorInfo &)> emergencyHook;
    std::function<void(const std::string &)> abortActiveRunHook;
    std::atomic<int> switchDelayForTestMs{0};
    std::map<std::string, std::shared_ptr<IDetector>> pluginDetectors;

    // Independent safety watchdog thread (not dependent on UI timers!)
    std::mutex watchdogMutex;
    std::condition_variable watchdogCv;
    bool watchdogStop = false;
    bool watchdogArmed = false;
    std::thread watchdogThread;

    Impl(HardwareSuite s, CalibrationCatalog &cat, AlarmAuditService &alm)
        : suite(s), catalog(cat), alarms(alm) {}

    IXRaySource *src(SourceId id) const {
        return id == SourceId::S600 ? suite.s600 : suite.s300;
    }
    IDetector *det(DetectorId id) const {
        return id == DetectorId::D4343 ? suite.d4343 : suite.dline;
    }

    // Locks mutex ONLY for state transition; invokes AlarmAuditService strictly
    // outside impl_->mutex to prevent any lock-order inversion (#7)!
    void enterFaultLocked(const ErrorInfo &err) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            state = SystemState::FaultLocked;
            currentLease.reset();
            manualXRayLeaseId = 0;
            manualXRayCoAttached = false;
            directCoLeaseId = 0;
            calibrationLeaseId = 0;
            pendingPair.reset();
        }
        alarms.raiseAlarm(AlarmSeverity::Critical,
                          err.deviceId.empty() ? "SYSTEM" : err.deviceId,
                          {}, 0, err.nativeCode,
                          "进入 FaultLocked 安全锁定：" + err.message);
    }

    static bool safetyMonitorConfirmedReal(const InterlockSnapshot &safeSnap) noexcept {
        return safeSnap.connection == ConnectionState::Connected &&
               !safeSnap.identity.simulated &&
               safeSnap.identity.hardwareConfirmed;
    }

    static bool realSourceInterlockPermitted(const SourceSnapshot &srcSnap,
                                             const InterlockSnapshot &safeSnap) noexcept {
        if (srcSnap.identity.simulated) return true;
        if (!srcSnap.identity.hardwareConfirmed) return false;
        if (safetyMonitorConfirmedReal(safeSnap)) {
            return safeSnap.allClear() && srcSnap.tubeHardwareInterlockReady();
        }
        return srcSnap.allowTubeInterlockWithoutSafetyIo &&
               srcSnap.tubeHardwareInterlockReady();
    }

    CommandResult requireEngineerAccess(const char *device, const char *op,
                                        std::uint64_t cmdId) {
        UserRole current{};
        bool locked = false;
        {
            std::lock_guard<std::mutex> lock(mutex);
            current = role;
            locked = sessionLocked;
        }
        if (locked || current == UserRole::Operator) {
            alarms.recordAudit(
                current, "RBAC", device, {}, cmdId, op,
                locked ? "权限拒绝：高权限会话已锁定，请先解锁再执行控制指令"
                       : "权限拒绝：操作员无权执行工程师/管理员控制指令",
                false);
            return CommandResult::rejected(
                ErrorInfo::make(
                    ErrorCategory::PermissionDenied, device, op,
                    locked ? "会话已锁定，请先解锁后再操作设备"
                           : "当前账号权限不足（需要工程师或管理员权限）"),
                cmdId);
        }
        return CommandResult::success(cmdId);
    }
};

DeviceManager::DeviceManager(HardwareSuite suite,
                             CalibrationCatalog &catalog,
                             AlarmAuditService &alarms)
    : impl_(std::make_unique<Impl>(suite, catalog, alarms)) {
    if (impl_->suite.safety) {
        impl_->suite.safety->setEventCallback([this](const InterlockSnapshot &snap) {
            if (!snap.allClear()) {
                const ErrorInfo err = snap.lastError.ok()
                    ? ErrorInfo::make(ErrorCategory::Interlock, "SAFETY",
                                      "InterlockTrip", "安全联锁状态失效或过期",
                                      900, true)
                    : snap.lastError;
                (void)emergencyStopAll(err.message);
            }
        });
    }

    // Start independent background safety watchdog (25 ms period)
    impl_->watchdogThread = std::thread([this]() {
        for (;;) {
            bool armed = false;
            {
                std::unique_lock<std::mutex> lk(impl_->watchdogMutex);
                impl_->watchdogCv.wait_for(lk, std::chrono::milliseconds(25), [this]() {
                    return impl_->watchdogStop;
                });
                if (impl_->watchdogStop) break;
                armed = impl_->watchdogArmed;
            }
            if (armed) {
                const auto st = systemState();
                if (st != SystemState::Unconfigured && st != SystemState::Switching) {
                    if (st == SystemState::FaultLocked) {
                        // Even when already FaultLocked, enforce immediate beam-off if any source is still emitting.
                        for (auto *s : {impl_->suite.s600, impl_->suite.s300}) {
                            if (s && s->snapshot().xrayActualOn.value_or(false)) {
                                (void)s->requestXRayOff(nextCommandId());
                            }
                        }
                    } else {
                        (void)checkRuntimeSafetyGate();
                    }
                }
            }
        }
    });
}

DeviceManager::~DeviceManager() {
    if (impl_) {
        // Clear external safety callback FIRST so no new interlock events enter
        // DeviceManager while the watchdog and state are being torn down (P1-04).
        if (impl_->suite.safety) {
            impl_->suite.safety->setEventCallback({});
        }
        {
            std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
            impl_->watchdogArmed = false;
            impl_->watchdogStop = true;
        }
        impl_->watchdogCv.notify_all();
        if (impl_->watchdogThread.joinable()) {
            impl_->watchdogThread.join();
        }
    }
}

CommandResult DeviceManager::connectAll() {
    const auto cmdId = nextCommandId();
    bool anyFailed = false;
    ErrorInfo firstErr;

    auto tryConn = [&](const char *name, CommandResult r) {
        impl_->alarms.recordAudit(currentRole(), "Connect", name, {}, cmdId,
                                  "connect", r.ok() ? "OK" : r.error.message,
                                  r.ok());
        if (!r.ok() && !anyFailed) {
            anyFailed = true;
            firstErr = r.error;
        }
    };

    if (impl_->suite.safety) tryConn("SAFETY", impl_->suite.safety->connect());
    if (impl_->suite.s300) tryConn("S300", impl_->suite.s300->connect());
    if (impl_->suite.s600) tryConn("S600", impl_->suite.s600->connect());
    if (impl_->suite.d4343) tryConn("D4343", impl_->suite.d4343->connect());
    if (impl_->suite.dline) tryConn("DLINE", impl_->suite.dline->connect());
    if (impl_->suite.motion) tryConn("MOTION", impl_->suite.motion->connect());
    if (impl_->suite.collimator) tryConn("COL600", impl_->suite.collimator->connect());
    if (impl_->suite.filter) tryConn("FILTER300", impl_->suite.filter->connect());

    // Never auto-enable X-ray or motion on connect (Section 2.3), and never clear FaultLocked!
    if (anyFailed) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->state != SystemState::FaultLocked) {
                impl_->state = SystemState::Unconfigured;
            }
        }
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, firstErr.deviceId, {},
                                 cmdId, firstErr.nativeCode, firstErr.message);
        return CommandResult::failed(firstErr, cmdId);
    }

    // Align initial active pair's passive auxiliary settings (filter slot / aperture) cleanly
    PairProfile prof{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        prof = impl_->catalog.pairProfile(impl_->activePair);
    }
    CommandRequest initReq{cmdId, "SYSTEM", "connectAll", {}};
    if (impl_->suite.collimator) {
        (void)impl_->suite.collimator->setAperture(prof.collimatorHorizMm,
                                                   prof.collimatorVertMm, initReq);
    }
    if (impl_->suite.filter) {
        (void)impl_->suite.filter->selectSlot(prof.filterSlot, initReq);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Idle;
        }
    }
    {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = true;
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::connectSimulatedDevices() {
    const auto cmdId = nextCommandId();
    bool anyFailed = false;
    ErrorInfo firstErr;
    bool safetyConnected = false;

    auto trySimConn = [&](const char *name, bool simulated, std::function<CommandResult()> fn) {
        if (!simulated) return;
        const auto r = fn();
        impl_->alarms.recordAudit(currentRole(), "Connect", name, {}, cmdId,
                                  "connectSimulated", r.ok() ? "OK" : r.error.message, r.ok());
        if (!r.ok() && !anyFailed) {
            anyFailed = true;
            firstErr = r.error;
        }
    };

    if (impl_->suite.safety) {
        const bool sim = impl_->suite.safety->snapshot().identity.simulated;
        trySimConn("SAFETY", sim, [&]() { return impl_->suite.safety->connect(); });
        safetyConnected = (impl_->suite.safety->snapshot().connection == ConnectionState::Connected);
    }
    if (impl_->suite.s300) {
        trySimConn("S300", impl_->suite.s300->snapshot().identity.simulated,
                   [&]() { return impl_->suite.s300->connect(); });
    }
    if (impl_->suite.s600) {
        trySimConn("S600", impl_->suite.s600->snapshot().identity.simulated,
                   [&]() { return impl_->suite.s600->connect(); });
    }
    if (impl_->suite.d4343) {
        trySimConn("D4343", impl_->suite.d4343->snapshot().identity.simulated,
                   [&]() { return impl_->suite.d4343->connect(); });
    }
    if (impl_->suite.dline) {
        trySimConn("DLINE", impl_->suite.dline->snapshot().identity.simulated,
                   [&]() { return impl_->suite.dline->connect(); });
    }
    if (impl_->suite.motion) {
        trySimConn("MOTION", impl_->suite.motion->snapshot().identity.simulated,
                   [&]() { return impl_->suite.motion->connect(); });
    }
    if (impl_->suite.collimator) {
        trySimConn("COL600", impl_->suite.collimator->snapshot().identity.simulated,
                   [&]() { return impl_->suite.collimator->connect(); });
    }
    if (impl_->suite.filter) {
        trySimConn("FILTER300", impl_->suite.filter->snapshot().identity.simulated,
                   [&]() { return impl_->suite.filter->connect(); });
    }

    if (anyFailed) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, firstErr.deviceId, {},
                                 cmdId, firstErr.nativeCode, firstErr.message);
        return CommandResult::failed(firstErr, cmdId);
    }

    PairProfile prof{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        prof = impl_->catalog.pairProfile(impl_->activePair);
    }
    CommandRequest initReq{cmdId, "SYSTEM", "connectSimulated", {}};
    if (impl_->suite.collimator && impl_->suite.collimator->snapshot().connection == ConnectionState::Connected) {
        (void)impl_->suite.collimator->setAperture(prof.collimatorHorizMm, prof.collimatorVertMm, initReq);
    }
    if (impl_->suite.filter && impl_->suite.filter->snapshot().connection == ConnectionState::Connected) {
        (void)impl_->suite.filter->selectSlot(prof.filterSlot, initReq);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    if (safetyConnected) {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = true;
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::connectSource(SourceId id) {
    const auto cmdId = nextCommandId();
    const auto st = systemState();
    if (st != SystemState::Unconfigured && st != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectSource",
            "仅在未配置或空闲状态下允许连接射线源"), cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "connectSource",
            "射线源实例未注册"), cmdId);
    }
    // Strictly read-only communication connect; NEVER auto-emits or runs warmup.
    const auto res = src->connect();
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "connect", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::disconnectSource(SourceId id) {
    const auto cmdId = nextCommandId();
    if (activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "disconnectSource",
            "存在活动采集、维护或出束租约，请先安全关束/停止后再断开射线源"), cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "disconnectSource",
            "射线源实例未注册"), cmdId);
    }
    const auto snap = src->snapshot();
    if (snap.xrayActualOn.value_or(false)) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Interlock, toString(id), "disconnectSource",
            "射线源当前正在出束，禁止直接断开连接，请先执行关束"), cmdId);
    }
    const auto res = src->disconnect();
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "disconnect", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::querySource(SourceId id) {
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "querySource",
            "射线源实例未注册"), cmdId);
    }
    const auto res = src->query();
    impl_->alarms.recordAudit(currentRole(), "Source", toString(id), {}, cmdId,
                              "query", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::connectDetector(DetectorId id) {
    const auto cmdId = nextCommandId();
    const auto st = systemState();
    if (st != SystemState::Unconfigured && st != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectDetector",
            "仅在未配置或空闲状态下允许连接探测器"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "connectDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->connect();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "connect", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Unconfigured) {
            impl_->state = SystemState::Idle;
        }
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::disconnectDetector(DetectorId id) {
    const auto cmdId = nextCommandId();
    syncDetectorCalibrationLease(id);
    if (activeLease().has_value()) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "disconnectDetector",
            "存在活动采集或维护租约，请先停止后再断开探测器"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "disconnectDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->disconnect();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "disconnect", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::queryDetector(DetectorId id) {
    const auto cmdId = nextCommandId();
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "queryDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->query();
    impl_->alarms.recordAudit(currentRole(), "Detector", toString(id), {}, cmdId,
                              "query", res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::configureDetector(DetectorId id,
                                               const DetectorConfigureParams &params) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "configureDetector", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "configureDetector",
            "仅在系统空闲时允许修改探测器模式、帧率或校正参数"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "configureDetector",
            "探测器实例未注册"), cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}};
    const auto res = det->configure(params, req);
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", toString(id), {}, cmdId,
                              "configure", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::setDetectorCorrections(DetectorId id,
                                                    bool offset,
                                                    bool gain,
                                                    bool defect) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "setDetectorCorrections", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "setDetectorCorrections",
            "仅在系统空闲时允许切换探测器硬件校正开关"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "setDetectorCorrections",
            "探测器实例未注册"), cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}};
    const auto res = det->setCorrections(offset, gain, defect, req);
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", toString(id), {}, cmdId,
                              "setCorrections", res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::startDetectorCalibration(DetectorId id,
                                                      bool gainCalibration,
                                                      int frameCount) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "startDetectorCalibration", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "startDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_calibration", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_calibration", lease};
    const auto res = det->runInternalCalibration(gainCalibration, frameCount, req);
    if (!res.ok()) {
        releaseLease(lease.leaseId, SystemState::Idle);
        impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                                  gainCalibration ? "startGainCal" : "startOffsetCal",
                                  res.error.message, false);
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
        return res;
    }
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->calibrationLeaseId = lease.leaseId;
        impl_->calibrationDetector = id;
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              gainCalibration ? "startGainCal" : "startOffsetCal",
                              "frames=" + std::to_string(frameCount), true);
    return res;
}

CommandResult DeviceManager::confirmDetectorCalibrationXRay(DetectorId id, bool xrayOn) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "confirmCalibrationXRay", cmdId);
    if (!authRes.ok()) return authRes;
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "confirmCalibrationXRay",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->confirmCalibrationXRay(xrayOn);
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              xrayOn ? "confirmXRayOn" : "confirmXRayOff",
                              res.ok() ? "OK" : res.error.message, res.ok());
    return res;
}

CommandResult DeviceManager::cancelDetectorCalibration(DetectorId id) {
    // Safety-critical stop/cancel is ALWAYS permitted regardless of role or session lock.
    const auto cmdId = nextCommandId();
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "cancelDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    const auto res = det->cancelCalibration();
    const bool stopped = res.ok() || !det->snapshot().calibrating;
    std::uint64_t leaseToRelease = 0;
    if (stopped) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->calibrationLeaseId != 0 && impl_->calibrationDetector == id) {
            leaseToRelease = impl_->calibrationLeaseId;
            impl_->calibrationLeaseId = 0;
        }
    }
    if (leaseToRelease != 0) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorCalib", toString(id), {}, cmdId,
                              "cancelCalibration", res.ok() ? "Canceled" : res.error.message,
                              res.ok());
    return res;
}

void DeviceManager::syncDetectorCalibrationLease(DetectorId id) {
    std::uint64_t leaseId = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->calibrationLeaseId != 0 && impl_->calibrationDetector == id) {
            leaseId = impl_->calibrationLeaseId;
        }
    }
    if (leaseId == 0) return;
    auto *det = impl_->det(id);
    if (!det) return;
    const auto snap = det->snapshot();
    if (!snap.calibrating) {
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->calibrationLeaseId == leaseId) {
                impl_->calibrationLeaseId = 0;
            }
        }
        releaseLease(leaseId, SystemState::Idle);
        const bool ok = (snap.calibrationProgress.stage == DetectorCalibrationStage::Completed);
        if (ok) {
            int liveFilterSlot = 0;
            if (impl_->suite.filter) {
                const auto fs = impl_->suite.filter->snapshot();
                if (fs.connection == ConnectionState::Connected &&
                    fs.quality == DataQuality::Fresh && fs.actualSlot > 0) {
                    liveFilterSlot = fs.actualSlot;
                }
            }
            for (const auto p : kAllPairs) {
                if (pairDetector(p) == id) {
                    impl_->catalog.updateCalibrationFilterBinding(
                        p, pairSource(p) == SourceId::S300 ? liveFilterSlot : 0,
                        snap.selectedModeId);
                }
            }
        }
        impl_->alarms.recordAudit(
            currentRole(), "DetectorCalib", toString(id), {}, nextCommandId(),
            "finishCalibration",
            ok ? "Completed"
               : (!snap.lastError.ok() ? snap.lastError.message
                                       : std::string(toString(snap.calibrationProgress.stage))),
            ok);
    }
}

CommandResult DeviceManager::exportDetectorTemplate(DetectorId id,
                                                    DetectorTemplateKind kind,
                                                    const std::filesystem::path &packageDir) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "exportDetectorTemplate", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "exportDetectorTemplate",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_template", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_template", lease};
    const auto res = det->exportCalibrationTemplate(kind, packageDir, req);
    releaseLease(lease.leaseId, SystemState::Idle);
    impl_->alarms.recordAudit(currentRole(), "DetectorTemplate", toString(id), {}, cmdId,
                              std::string("export:") + toString(kind),
                              res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::importDetectorTemplate(DetectorId id,
                                                    DetectorTemplateKind kind,
                                                    const std::filesystem::path &packageDir) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "importDetectorTemplate", cmdId);
    if (!authRes.ok()) return authRes;
    syncDetectorCalibrationLease(id);
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "importDetectorTemplate",
            "探测器实例未注册"), cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("detector_template", SystemState::Maintenance,
                                       false, true, false, &lease);
    if (!leaseRes.ok()) return leaseRes;

    CommandRequest req{cmdId, toString(id), "detector_template", lease};
    const auto res = det->importCalibrationTemplate(kind, packageDir, req);
    releaseLease(lease.leaseId, SystemState::Idle);
    impl_->alarms.recordAudit(currentRole(), "DetectorTemplate", toString(id), {}, cmdId,
                              std::string("import:") + toString(kind),
                              res.ok() ? "OK" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {},
                                 cmdId, res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::checkEngineerAccess(const char *device, const char *operation) {
    return impl_->requireEngineerAccess(device, operation, nextCommandId());
}

void DeviceManager::disconnectAll() {
    {
        std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
        impl_->watchdogArmed = false;
    }
    (void)manualXRayOffAll();
    (void)stopAllMotion();
    if (impl_->suite.d4343) (void)impl_->suite.d4343->disconnect();
    if (impl_->suite.dline) (void)impl_->suite.dline->disconnect();
    if (impl_->suite.s300) (void)impl_->suite.s300->disconnect();
    if (impl_->suite.s600) (void)impl_->suite.s600->disconnect();
    if (impl_->suite.collimator) (void)impl_->suite.collimator->disconnect();
    if (impl_->suite.filter) (void)impl_->suite.filter->disconnect();
    if (impl_->suite.motion) (void)impl_->suite.motion->disconnect();
    if (impl_->suite.safety) (void)impl_->suite.safety->disconnect();

    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->currentLease.reset();
    impl_->manualXRayLeaseId = 0;
    impl_->manualXRayCoAttached = false;
    impl_->directCoLeaseId = 0;
    impl_->calibrationLeaseId = 0;
    impl_->state = SystemState::Unconfigured;
}

SystemState DeviceManager::systemState() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->state;
}

PairId DeviceManager::activePair() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->activePair;
}

std::optional<PairId> DeviceManager::pendingSwitchTarget() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->pendingPair;
}

std::uint64_t DeviceManager::pairGeneration() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->pairGen;
}

std::uint64_t DeviceManager::currentAcquisitionEpoch() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->epochCounter;
}

std::uint64_t DeviceManager::allocateNextAcquisitionEpoch() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return ++impl_->epochCounter;
}

std::uint64_t DeviceManager::nextCommandId() {
    return ++impl_->cmdCounter;
}

UserRole DeviceManager::currentRole() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->role;
}

std::string DeviceManager::currentUserId() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->userId;
}

bool DeviceManager::isSessionLocked() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->sessionLocked;
}

void DeviceManager::setCurrentRole(UserRole role) {
    std::string activeId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->role = role;
        activeId = impl_->userId;
    }
    impl_->alarms.setActiveActor(activeId, role);
}

void DeviceManager::setActiveUser(const std::string &userId, UserRole role, bool sessionLocked) {
    const std::string normalized = userId.empty() ? "operator" : userId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->userId = normalized;
        impl_->role = role;
        impl_->sessionLocked = sessionLocked;
    }
    impl_->alarms.setActiveActor(normalized, role);
}

IXRaySource *DeviceManager::source(SourceId id) const { return impl_->src(id); }
IDetector *DeviceManager::detector(DetectorId id) const { return impl_->det(id); }
IXRaySource *DeviceManager::activeSource() const {
    return impl_->src(pairSource(activePair()));
}
IXRaySource *DeviceManager::inactiveSource() const {
    const auto active = pairSource(activePair());
    return impl_->src(active == SourceId::S600 ? SourceId::S300 : SourceId::S600);
}
IDetector *DeviceManager::activeDetector() const {
    return impl_->det(pairDetector(activePair()));
}
IMotionController *DeviceManager::motion() const { return impl_->suite.motion; }
ICollimator *DeviceManager::collimator() const { return impl_->suite.collimator; }
IFilterChanger *DeviceManager::filterChanger() const { return impl_->suite.filter; }
ISafetyMonitor *DeviceManager::safetyMonitor() const { return impl_->suite.safety; }

CommandResult DeviceManager::registerPluginDetector(
    std::string pluginId,
    std::shared_ptr<IDetector> detector) {
    const auto cmdId = nextCommandId();
    if (pluginId.empty() || !detector) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "PluginDetector",
                            "registerPluginDetector", "插件探测器 ID 与实例不能为空"),
            cmdId);
    }
    UserRole actorRole{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        actorRole = impl_->role;
        impl_->pluginDetectors[pluginId] = std::move(detector);
    }
    impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                              "registerPluginDetector",
                              "已注册外部探测器插件", true);
    return CommandResult::success(cmdId);
}

void DeviceManager::unregisterPluginDetector(const std::string &pluginId) {
    std::shared_ptr<IDetector> removed;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const auto it = impl_->pluginDetectors.find(pluginId);
        if (it != impl_->pluginDetectors.end()) {
            removed = std::move(it->second);
            impl_->pluginDetectors.erase(it);
        }
    }
    if (removed) {
        (void)removed->disconnect();
    }
}

std::shared_ptr<IDetector> DeviceManager::pluginDetector(
    const std::string &pluginId) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    const auto it = impl_->pluginDetectors.find(pluginId);
    return it != impl_->pluginDetectors.end() ? it->second : nullptr;
}

std::vector<std::string> DeviceManager::pluginDetectorIds() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    std::vector<std::string> ids;
    ids.reserve(impl_->pluginDetectors.size());
    for (const auto &[id, _] : impl_->pluginDetectors) {
        ids.push_back(id);
    }
    return ids;
}

CommandResult DeviceManager::acquirePluginDetectorFrame(
    const std::string &pluginId,
    std::chrono::milliseconds timeout,
    ImageFrame *outFrame) {
    const auto cmdId = nextCommandId();
    if (pluginId.empty() || !outFrame) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "PluginDetector",
                            "acquirePluginDetectorFrame", "探测器 ID 或输出帧指针无效"),
            cmdId);
    }

    std::shared_ptr<IDetector> det;
    SystemState st{};
    UserRole actorRole{};
    std::string userId;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        st = impl_->state;
        actorRole = impl_->role;
        userId = impl_->userId;
        const auto it = impl_->pluginDetectors.find(pluginId);
        if (it != impl_->pluginDetectors.end()) det = it->second;
    }
    if (!det) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, pluginId,
                            "acquirePluginDetectorFrame", "探测器插件未加载或未就绪"),
            cmdId);
    }
    if (st == SystemState::FaultLocked) {
        impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                                  "acquirePluginDetectorFrame",
                                  "系统处于 FaultLocked 安全锁定，禁止插件采帧", false);
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, pluginId,
                            "acquirePluginDetectorFrame",
                            "系统处于 FaultLocked 安全锁定，禁止探测器采帧"),
            cmdId);
    }

    const ErrorInfo gateErr = evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                                  "acquirePluginDetectorFrame",
                                  "安全联锁门禁拦截：" + gateErr.message, false);
        return CommandResult::rejected(gateErr, cmdId);
    }

    CommandRequest req;
    req.commandId = cmdId;
    req.deviceId = pluginId;

    const auto snap = det->snapshot();
    if (snap.connection != ConnectionState::Connected) {
        const auto connRes = det->connect();
        if (!connRes.ok()) {
            return connRes;
        }
    }
    const auto epoch = allocateNextAcquisitionEpoch();
    const auto startRes = det->start(epoch, req);
    if (!startRes.ok()) {
        return startRes;
    }
    const auto trigRes = det->softwareTrigger(req);
    if (!trigRes.ok()) {
        (void)det->stop(cmdId);
        return trigRes;
    }
    auto frame = det->pollFrame(timeout);
    (void)det->stop(cmdId);
    if (!frame.has_value()) {
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::Timeout, pluginId,
                            "pollFrame", "插件探测器超时未返回帧数据"),
            cmdId);
    }
    *outFrame = std::move(*frame);
    impl_->alarms.recordAudit(actorRole, "Plugin", pluginId, {}, cmdId,
                              "acquirePluginDetectorFrame", "外部探测器插件采帧完成", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::acquireLease(const std::string &ownerId,
                                          SystemState targetState,
                                          bool allowXRay,
                                          bool allowDetector,
                                          bool allowMotion,
                                          DeviceLease *outLease) {
    const auto cmdId = nextCommandId();
    if (allowXRay) {
        const auto gateErr = checkRuntimeSafetyGateScoped(
            std::chrono::milliseconds(5000), true, allowDetector, false);
        if (!gateErr.ok()) {
            return CommandResult::rejected(gateErr, cmdId);
        }
    }

    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "acquireLease",
                            "系统处于 FaultLocked 安全锁定，禁止新采集或出束"),
            cmdId);
    }
    // Allow detector-only direct preview/capture ("detector_direct") to co-operate
    // with an active manual X-ray emission ("manual_xray") on the same active pair.
    if (ownerId == "detector_direct" && !allowXRay && allowDetector && !allowMotion &&
        impl_->currentLease.has_value() &&
        impl_->currentLease->ownerId == "manual_xray" &&
        impl_->manualXRayLeaseId == impl_->currentLease->leaseId &&
        impl_->directCoLeaseId == 0 &&
        impl_->currentLease->pair == impl_->activePair) {
        DeviceLease coLease;
        coLease.leaseId = ++impl_->nextLeaseId;
        coLease.pairGeneration = impl_->pairGen;
        coLease.pair = impl_->activePair;
        coLease.ownerId = ownerId;
        coLease.allowXRay = false;
        coLease.allowDetector = true;
        coLease.allowMotion = false;
        impl_->directCoLeaseId = coLease.leaseId;
        impl_->currentLease->allowDetector = true;
        if (outLease) *outLease = coLease;
        return CommandResult::success(cmdId);
    }
    if (impl_->state != SystemState::Idle || impl_->currentLease.has_value()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "acquireLease",
                            "系统当前非空闲或资源租约已被占用"),
            cmdId);
    }

    // Verify real-source safety interlock contract (R01) and inactive source OFF before granting X-Ray lease!
    if (allowXRay) {
        const SourceId activeId = pairSource(impl_->activePair);
        auto *actSrc = impl_->src(activeId);
        if (!actSrc) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::NotReady, toString(activeId),
                                "acquireLease", "当前活动射线源未注册"),
                cmdId);
        }
        const auto actSnap = actSrc->snapshot();
        if (!actSnap.identity.simulated) {
            const auto safeSnap = impl_->suite.safety ? impl_->suite.safety->snapshot()
                                                      : InterlockSnapshot{};
            if (!Impl::realSourceInterlockPermitted(actSnap, safeSnap)) {
                const std::string msg =
                    actSnap.allowTubeInterlockWithoutSafetyIo
                        ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，拒绝授予出束或维护租约（R01-TubeInterlock）"
                        : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源授予出束或维护租约（R01）";
                return CommandResult::rejected(
                    ErrorInfo::make(
                        ErrorCategory::Interlock, toString(activeId),
                        "acquireLease", msg, 901, true),
                    cmdId);
            }
        }
        const SourceId otherId =
            activeId == SourceId::S600 ? SourceId::S300 : SourceId::S600;
        if (auto *other = impl_->src(otherId)) {
            const auto otherSnap = other->snapshot();
            if (!otherSnap.confirmedXRayOff()) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::Interlock, toString(otherId),
                                    "acquireLease",
                                    "非活动射线源未确认处于实际关束状态，拒绝授予新出束租约（Section 2.3）"),
                    cmdId);
            }
        }
    }

    DeviceLease lease;
    lease.leaseId = ++impl_->nextLeaseId;
    lease.pairGeneration = impl_->pairGen;
    lease.pair = impl_->activePair;
    lease.ownerId = ownerId;
    lease.allowXRay = allowXRay;
    lease.allowDetector = allowDetector;
    lease.allowMotion = allowMotion;

    impl_->currentLease = lease;
    impl_->state = targetState;
    if (outLease) *outLease = lease;
    return CommandResult::success(cmdId);
}

void DeviceManager::releaseLease(std::uint64_t leaseId, SystemState nextState) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->directCoLeaseId != 0 && impl_->directCoLeaseId == leaseId) {
        impl_->directCoLeaseId = 0;
        if (impl_->currentLease.has_value()) {
            impl_->currentLease->allowDetector = false;
        }
        return;
    }
    // T05: Stale commands with old leaseId cannot release a newer lease!
    if (!impl_->currentLease.has_value() ||
        impl_->currentLease->leaseId != leaseId) {
        return;
    }
    if (impl_->directCoLeaseId != 0 && nextState != SystemState::FaultLocked) {
        DeviceLease promoted;
        promoted.leaseId = impl_->directCoLeaseId;
        promoted.pairGeneration = impl_->pairGen;
        promoted.pair = impl_->activePair;
        promoted.ownerId = "detector_direct";
        promoted.allowXRay = false;
        promoted.allowDetector = true;
        promoted.allowMotion = false;
        impl_->directCoLeaseId = 0;
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
        impl_->currentLease = promoted;
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Acquiring;
        }
        return;
    }
    if (impl_->manualXRayCoAttached && impl_->manualXRayLeaseId == leaseId &&
        nextState != SystemState::FaultLocked) {
        DeviceLease promoted;
        promoted.leaseId = ++impl_->nextLeaseId;
        promoted.pairGeneration = impl_->pairGen;
        promoted.pair = impl_->activePair;
        promoted.ownerId = "manual_xray";
        promoted.allowXRay = true;
        promoted.allowDetector = false;
        promoted.allowMotion = false;
        impl_->manualXRayLeaseId = promoted.leaseId;
        impl_->manualXRayCoAttached = false;
        impl_->currentLease = promoted;
        if (impl_->state != SystemState::FaultLocked) {
            impl_->state = SystemState::Maintenance;
        }
        return;
    }
    impl_->currentLease.reset();
    if (impl_->manualXRayLeaseId == leaseId) {
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
    }
    if (impl_->state != SystemState::FaultLocked) {
        impl_->state = nextState;
    }
}

std::optional<DeviceLease> DeviceManager::activeLease() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->currentLease;
}

CommandResult DeviceManager::setSourceParameters(SourceId id, double kv,
                                                 double microAmp) {
    return setSourceParametersAdvanced(
        id, kv, microAmp, std::nullopt, SourceOutControlMode::TargetCurrent);
}

CommandResult DeviceManager::setSourceParametersAdvanced(
    SourceId id, double kv, double microAmp,
    std::optional<double> targetPowerWatts,
    SourceOutControlMode controlMode) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "setSourceParameters", cmdId);
    if (!authRes.ok()) return authRes;
    const auto state = systemState();
    if (state != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(
                state == SystemState::FaultLocked ? ErrorCategory::Interlock : ErrorCategory::Busy,
                toString(id), "setSourceParameters",
                "仅系统处于待机（Idle）状态时允许修改射线源电压/电流（P1-08）"),
            cmdId);
    }
    if (pairSource(activePair()) != id) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "setSourceParameters",
                            "拒绝操作非当前活动组合的射线源（T02）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id), "configure",
                            "源实例不存在"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(id), "manual", {}, std::chrono::milliseconds(5000)};
    const auto res = (controlMode == SourceOutControlMode::TargetCurrent && !targetPowerWatts.has_value())
                         ? src->configure(kv, microAmp, req)
                         : src->configureAdvanced(kv, microAmp, targetPowerWatts, controlMode, req);
    std::string detail = "kV=" + std::to_string(kv) + ", uA=" + std::to_string(microAmp) +
                         ", mode=" + toString(controlMode);
    if (targetPowerWatts.has_value()) {
        detail += ", W=" + std::to_string(*targetPowerWatts);
    }
    impl_->alarms.recordAudit(
        currentRole(), "SourceConfig", toString(id), {}, cmdId, "configure",
        detail, res.ok());
    return res;
}

CommandResult DeviceManager::selectS600Focus(FocalSpot spot) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("S600", "selectFocus", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "S600", "selectFocus",
                            "采集或维护运行中锁定大小焦点切换（Section 3.2/T07）"),
            cmdId);
    }
    if (pairSource(activePair()) != SourceId::S600) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "S600", "selectFocus",
                            "S600 非当前活动源"),
            cmdId);
    }
    if (!impl_->suite.s600) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "S600", "selectFocus",
                            "S600 射线源未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "S600", "manual", {}};
    const auto res = impl_->suite.s600->selectFocus(spot, req);
    impl_->alarms.recordAudit(currentRole(), "Focus", "S600", {}, cmdId,
                              "selectFocus", toString(spot), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "S600", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::setCollimatorAperture(double horizMm,
                                                   double vertMm) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("COL600", "setAperture", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "COL600", "setAperture",
                            "采集期间锁定准直钨门开口（Section 3.2/T07）"),
            cmdId);
    }
    if (!impl_->suite.collimator) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "COL600", "setAperture",
                            "COL600 未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "COL600", "manual", {}};
    const auto res = impl_->suite.collimator->setAperture(horizMm, vertMm, req);
    impl_->alarms.recordAudit(
        currentRole(), "Collimator", "COL600", {}, cmdId, "setAperture",
        "H=" + std::to_string(horizMm) + ", V=" + std::to_string(vertMm), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "COL600", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::selectS300FilterSlot(int slotIndex) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("FILTER300", "selectSlot", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "FILTER300", "selectSlot",
                            "自动扫描占用运动轴期间锁定滤波片档位（Section 3.2/T07）"),
            cmdId);
    }
    if (!impl_->suite.filter) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "FILTER300", "selectSlot",
                            "FILTER300 未注册"),
            cmdId);
    }
    CommandRequest req{cmdId, "FILTER300", "manual", {}};
    const auto res = impl_->suite.filter->selectSlot(slotIndex, req);
    impl_->alarms.recordAudit(currentRole(), "Filter", "FILTER300", {}, cmdId,
                              "selectSlot", std::to_string(slotIndex), res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, "FILTER300", {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::runSourceMaintenance(SourceId id,
                                                  SourceMaintenanceKind kind) {
    return runSourceMaintenanceWithOptions(id, kind, std::nullopt);
}

CommandResult DeviceManager::runSourceMaintenanceWithOptions(
    SourceId id, SourceMaintenanceKind kind, std::optional<double> limitedKv) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "runSourceMaintenance", cmdId);
    if (!authRes.ok()) return authRes;
    if (pairSource(activePair()) != id) {
        // Section 2.3 / T02 / T09: Maintenance may emit X-rays and MUST NOT bypass active source authorization!
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "runSourceMaintenance",
                            "禁止对非活动射线源执行预热/刷新/维护操作（T02/T09）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id),
                            "runSourceMaintenance", "射线源实例未注册"),
            cmdId);
    }
    DeviceLease lease{};
    const auto leaseRes = acquireLease("maintenance", SystemState::Maintenance,
                                       true, false, false, &lease);
    if (!leaseRes.ok()) {
        return leaseRes;
    }

    CommandRequest req{cmdId, toString(id), "maintenance", lease};
    const auto res = limitedKv.has_value()
                         ? src->runMaintenanceWithOptions(kind, limitedKv, req)
                         : src->runMaintenance(kind, req);
    const auto offRes = src->requestXRayOff(nextCommandId());
    const bool confirmedOff = src->snapshot().confirmedXRayOff();
    if (!offRes.ok() || !confirmedOff) {
        const ErrorInfo offErr = !offRes.ok()
            ? offRes.error
            : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                              "runSourceMaintenance",
                              "维护结束无法核实射线源已安全关束，已进入 FaultLocked（R03）",
                              0, true);
        impl_->enterFaultLocked(offErr);
        releaseLease(lease.leaseId, SystemState::FaultLocked);
        impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {},
                                  cmdId, "runMaintenance", offErr.message, false);
        return CommandResult::failed(offErr, cmdId);
    }
    releaseLease(lease.leaseId, SystemState::Idle);

    impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {},
                              cmdId, std::string("runMaintenance:") + toString(kind),
                              res.ok() ? "Completed" : res.error.message, res.ok());
    if (!res.ok()) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {}, cmdId,
                                 res.error.nativeCode, res.error.message);
    }
    return res;
}

CommandResult DeviceManager::cancelSourceMaintenance(SourceId id) {
    // Safety-critical cancellation is ALWAYS reachable regardless of role or session lock.
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "cancelSourceMaintenance",
            "射线源实例未注册"), cmdId);
    }
    const auto res = src->cancelMaintenance(cmdId);
    impl_->alarms.recordAudit(currentRole(), "Maintenance", toString(id), {}, cmdId,
                              "cancelMaintenance", res.ok() ? "Canceled" : res.error.message,
                              res.ok());
    if (!res.ok() && !src->snapshot().confirmedXRayOff()) {
        impl_->enterFaultLocked(res.error);
        return CommandResult::failed(res.error, cmdId);
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::manualSourceXRayOn(SourceId id) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "manualSourceXRayOn", cmdId);
    if (!authRes.ok()) return authRes;
    if (pairSource(activePair()) != id) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                            "manualSourceXRayOn",
                            "拒绝向非当前活动组合的射线源下发手动出束指令（T02）"),
            cmdId);
    }
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "manualSourceXRayOn",
            "射线源实例未注册"), cmdId);
    }
    DeviceLease lease{};
    bool coAttached = false;
    {
        // Check if a detector-only direct preview or interactive Gain calibration
        // lease is already active on the same pair; if so, co-attach X-ray authorization
        // after running the exact same safety & R01 interlock checks!
        std::optional<DeviceLease> existing;
        SystemState curSt{};
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            existing = impl_->currentLease;
            curSt = impl_->state;
        }
        if (existing.has_value() && curSt != SystemState::FaultLocked &&
            !existing->allowXRay && !existing->allowMotion &&
            (existing->ownerId == "detector_direct" ||
             existing->ownerId == "detector_calibration") &&
            pairSource(existing->pair) == id) {
            const auto gateErr = checkRuntimeSafetyGateScoped(
                std::chrono::milliseconds(5000), true, existing->allowDetector, false);
            if (!gateErr.ok()) return CommandResult::rejected(gateErr, cmdId);

            const auto actSnap = src->snapshot();
            if (!actSnap.identity.simulated) {
                const auto safeSnap = impl_->suite.safety ? impl_->suite.safety->snapshot()
                                                          : InterlockSnapshot{};
                if (!Impl::realSourceInterlockPermitted(actSnap, safeSnap)) {
                    const std::string msg =
                        actSnap.allowTubeInterlockWithoutSafetyIo
                            ? "射线源本体硬件联锁/真空/冷却/状态未满足出束条件，拒绝授予出束租约（R01-TubeInterlock）"
                            : "混合实机模式仅允许只读遥测与通信调试：安全联锁未接实机确认，禁止向真实射线源授予出束租约（R01）";
                    return CommandResult::rejected(
                        ErrorInfo::make(ErrorCategory::Interlock, toString(id),
                                        "manualSourceXRayOn", msg, 901, true),
                        cmdId);
                }
            }
            const SourceId otherId = (id == SourceId::S600) ? SourceId::S300 : SourceId::S600;
            if (auto *other = impl_->src(otherId)) {
                if (!other->snapshot().confirmedXRayOff()) {
                    return CommandResult::rejected(
                        ErrorInfo::make(ErrorCategory::Interlock, toString(otherId),
                                        "manualSourceXRayOn",
                                        "非活动射线源未确认处于实际关束状态，拒绝出束（Section 2.3）"),
                        cmdId);
                }
            }
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (!impl_->currentLease.has_value() ||
                impl_->currentLease->leaseId != existing->leaseId ||
                impl_->currentLease->allowXRay ||
                impl_->state == SystemState::FaultLocked) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::LeaseConflict, toString(id),
                                    "manualSourceXRayOn", "资源租约状态已变化，请重试"),
                    cmdId);
            }
            impl_->currentLease->allowXRay = true;
            lease = *impl_->currentLease;
            impl_->manualXRayLeaseId = lease.leaseId;
            impl_->manualXRaySource = id;
            impl_->manualXRayCoAttached = true;
            coAttached = true;
        }
    }
    if (!coAttached) {
        const auto leaseRes = acquireLease("manual_xray", SystemState::Maintenance,
                                           true, false, false, &lease);
        if (!leaseRes.ok()) {
            return leaseRes;
        }
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->manualXRayLeaseId = lease.leaseId;
        impl_->manualXRaySource = id;
        impl_->manualXRayCoAttached = false;
    }

    CommandRequest req{cmdId, toString(id), "manual_xray", lease};
    const auto res = src->requestXRayOn(req);
    if (!res.ok()) {
        const auto offRes = src->requestXRayOff(nextCommandId());
        const bool confirmedOff = src->snapshot().confirmedXRayOff();
        if (!offRes.ok() || !confirmedOff) {
            const ErrorInfo offErr = !offRes.ok()
                ? offRes.error
                : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                                  "manualSourceXRayOn",
                                  "手动出束失败后无法确认安全关束，已进入 FaultLocked（R03）",
                                  0, true);
            (void)emergencyStopAll(offErr.message);
            releaseLease(lease.leaseId, SystemState::FaultLocked);
        } else if (coAttached) {
            std::uint64_t promotedLeaseId = 0;
            {
                std::lock_guard<std::mutex> lock(impl_->mutex);
                if (impl_->manualXRayCoAttached &&
                    impl_->currentLease.has_value() &&
                    impl_->currentLease->leaseId == lease.leaseId) {
                    impl_->currentLease->allowXRay = false;
                    impl_->manualXRayLeaseId = 0;
                    impl_->manualXRayCoAttached = false;
                } else if (!impl_->manualXRayCoAttached && impl_->manualXRayLeaseId != 0) {
                    promotedLeaseId = impl_->manualXRayLeaseId;
                } else {
                    impl_->manualXRayLeaseId = 0;
                    impl_->manualXRayCoAttached = false;
                }
            }
            if (promotedLeaseId != 0) {
                releaseLease(promotedLeaseId, SystemState::Idle);
            }
        } else {
            releaseLease(lease.leaseId, SystemState::Idle);
        }
        impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                                  "manualXRayOn", res.error.message, false);
        impl_->alarms.raiseAlarm(AlarmSeverity::Error, toString(id), {}, cmdId,
                                 res.error.nativeCode, res.error.message);
        return res;
    }

    impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                              "manualXRayOn", "Manual X-Ray ON active", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::manualSourceXRayOff(SourceId id) {
    // Safety-critical X-Ray OFF is ALWAYS reachable regardless of role or session lock.
    const auto cmdId = nextCommandId();
    auto *src = impl_->src(id);
    if (!src) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "manualSourceXRayOff",
            "射线源实例未注册"), cmdId);
    }
    auto res = src->requestXRayOff(cmdId);
    const auto snap = src->snapshot();
    const bool readOnlyAlreadyOff =
        !res.ok() && res.error.category == ErrorCategory::PermissionDenied &&
        snap.confirmedXRayOff();
    const bool ok = res.ok() || readOnlyAlreadyOff;
    const bool safeOff = (snap.connection == ConnectionState::Disconnected) ||
                         snap.confirmedXRayOff();

    std::uint64_t leaseToRelease = 0;
    bool wasCoAttached = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->manualXRayLeaseId != 0 && impl_->manualXRaySource == id) {
            leaseToRelease = impl_->manualXRayLeaseId;
            wasCoAttached = impl_->manualXRayCoAttached;
            impl_->manualXRayLeaseId = 0;
            impl_->manualXRayCoAttached = false;
            if (wasCoAttached && impl_->currentLease.has_value() &&
                impl_->currentLease->leaseId == leaseToRelease) {
                impl_->currentLease->allowXRay = false;
            }
        }
    }

    if (!ok || !safeOff) {
        const ErrorInfo offErr = !ok
            ? res.error
            : ErrorInfo::make(ErrorCategory::Unknown, toString(id),
                              "manualSourceXRayOff",
                              "无法核实射线源实际已关束，已进入 FaultLocked（R03）",
                              0, true);
        (void)emergencyStopAll(offErr.message);
        if (leaseToRelease != 0) {
            releaseLease(leaseToRelease, SystemState::FaultLocked);
        }
        impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                                  "manualXRayOff", offErr.message, false);
        return CommandResult::failed(offErr, cmdId);
    }

    if (leaseToRelease != 0 && !wasCoAttached) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    impl_->alarms.recordAudit(currentRole(), "Safety", toString(id), {}, cmdId,
                              "manualXRayOff",
                              readOnlyAlreadyOff ? "Confirmed OFF (ReadOnly telemetry)"
                                                 : "Confirmed OFF",
                              true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::manualXRayOffAll() {
    const auto cmdId = nextCommandId();
    bool ok = true;
    ErrorInfo err;
    for (auto *s : {impl_->suite.s600, impl_->suite.s300}) {
        if (!s) continue;
        const auto r = s->requestXRayOff(cmdId);
        const auto snap = s->snapshot();
        const bool readOnlyAlreadyOff =
            !r.ok() && r.error.category == ErrorCategory::PermissionDenied &&
            snap.confirmedXRayOff();
        const bool stepOk = r.ok() || readOnlyAlreadyOff;
        const bool safeOff = (snap.connection == ConnectionState::Disconnected) ||
                             snap.confirmedXRayOff();
        if (!stepOk || !safeOff) {
            if (ok) {
                ok = false;
                err = !stepOk
                          ? r.error
                          : ErrorInfo::make(ErrorCategory::Unknown,
                                            snap.identity.logicalId.empty() ? "ALL_SOURCES"
                                                                            : snap.identity.logicalId,
                                            "manualXRayOffAll",
                                            "无法核实射线源实际已关束，已进入 FaultLocked（R03）",
                                            903, true);
            }
        }
    }
    std::uint64_t leaseToRelease = 0;
    bool wasCoAttached = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->manualXRayLeaseId != 0) {
            leaseToRelease = impl_->manualXRayLeaseId;
            wasCoAttached = impl_->manualXRayCoAttached;
            impl_->manualXRayLeaseId = 0;
            impl_->manualXRayCoAttached = false;
            if (wasCoAttached && impl_->currentLease.has_value() &&
                impl_->currentLease->leaseId == leaseToRelease) {
                impl_->currentLease->allowXRay = false;
            }
        }
    }
    impl_->alarms.recordAudit(currentRole(), "Safety", "ALL_SOURCES", {}, cmdId,
                              "manualXRayOffAll", ok ? "Confirmed OFF" : err.message,
                              ok);
    if (!ok) {
        (void)emergencyStopAll(err.message);
        if (leaseToRelease != 0) {
            releaseLease(leaseToRelease, SystemState::FaultLocked);
        }
        return CommandResult::failed(err, cmdId);
    }
    if (leaseToRelease != 0 && !wasCoAttached) {
        releaseLease(leaseToRelease, SystemState::Idle);
    }
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::emergencyStopAll(const std::string &reason) {
    const auto cmdId = nextCommandId();
    std::function<void(const ErrorInfo &)> hook;
    const ErrorInfo err = ErrorInfo::make(
        ErrorCategory::Interlock, "SYSTEM", "emergencyStopAll", reason, 999, true);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        hook = impl_->emergencyHook;
    }
    impl_->enterFaultLocked(err);
    // Notify active acquisition thread FIRST so it stops issuing commands before
    // blocking hardware stop RPCs complete (P1-06), then stop all devices in parallel.
    if (hook) hook(err);
    std::vector<std::future<void>> stopJobs;
    if (impl_->suite.s600) {
        stopJobs.push_back(std::async(std::launch::async, [s = impl_->suite.s600, cmdId]() {
            (void)s->requestXRayOff(cmdId);
        }));
    }
    if (impl_->suite.s300) {
        stopJobs.push_back(std::async(std::launch::async, [s = impl_->suite.s300, cmdId]() {
            (void)s->requestXRayOff(cmdId);
        }));
    }
    if (impl_->suite.motion) {
        stopJobs.push_back(std::async(std::launch::async, [m = impl_->suite.motion]() {
            (void)m->stopAll(true);
        }));
    }
    if (impl_->suite.d4343) {
        stopJobs.push_back(std::async(std::launch::async, [d = impl_->suite.d4343, cmdId]() {
            if (d->snapshot().calibrating) {
                (void)d->cancelCalibration();
            }
            (void)d->stop(cmdId);
        }));
    }
    if (impl_->suite.dline) {
        stopJobs.push_back(std::async(std::launch::async, [d = impl_->suite.dline, cmdId]() {
            if (d->snapshot().calibrating) {
                (void)d->cancelCalibration();
            }
            (void)d->stop(cmdId);
        }));
    }
    for (auto &job : stopJobs) {
        if (job.valid()) job.wait();
    }
    return CommandResult::success(cmdId);
}

bool DeviceManager::canManualMotionOperate() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked ||
        impl_->state == SystemState::Switching ||
        impl_->state == SystemState::Stopping ||
        impl_->state == SystemState::Unconfigured) {
        return false;
    }
    if (impl_->currentLease.has_value() && impl_->currentLease->allowMotion) {
        return false;
    }
    return true;
}

CommandResult DeviceManager::moveAxisAbsolute(AxisId axis, double targetPos,
                                              double speed) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "moveAxisAbsolute", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate()) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis),
                            "moveAxisAbsolute", "当前自动扫描占用运动轴或系统锁定，禁止手动移动机构"),
            cmdId);
    }
    if (!impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "MOTION", "move", "运动控制未连接"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    const auto state=impl_->suite.motion->snapshot();const auto *a=state.axis(axis);
    if(!a) return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","move","未知轴"),cmdId);
    const auto budget=manualBudget(req,targetPos-a->position,speed);if(!budget.ok()) return budget;
    const auto res = impl_->suite.motion->moveAbsolute(axis, targetPos, speed, req);
    impl_->alarms.recordAudit(
        currentRole(), "Motion", toString(axis), {}, cmdId, "moveAbsolute",
        "pos=" + std::to_string(targetPos), res.ok());
    return res;
}

CommandResult DeviceManager::jogAxisStart(AxisId axis, int dir, double speed,std::function<bool()> isCanceled) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "jogAxisStart", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate() || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis), "jogStart",
                            "当前状态禁止手动点动"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    req.isCanceled=std::move(isCanceled);
    return impl_->suite.motion->jogStart(axis, dir, speed, req);
}

CommandResult DeviceManager::jogAxisStop(AxisId axis) {
    if (!impl_->suite.motion) return CommandResult::success();
    return impl_->suite.motion->jogStop(axis);
}

void DeviceManager::renewJogIntent(AxisId axis) {
    if(impl_->suite.motion && currentRole()!=UserRole::Operator && !isSessionLocked() && canManualMotionOperate())
        impl_->suite.motion->renewJogIntent(axis);
}

CommandResult DeviceManager::initializeCtPosition() {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("MOTION", "initializeCtPosition", cmdId);
    if (!authRes.ok()) return authRes;
    if (!canManualMotionOperate() || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "MOTION", "initializeCtPosition",
                            "当前状态禁止执行 CT 轴初始化定位"),
            cmdId);
    }
    // [FX300PositionInit]: Simultaneous 4-axis move at uniform 10 mm/s (clamped by axis config max)
    const std::vector<std::pair<AxisId, double>> targets = {
        {AxisId::DZ, -863.31},
        {AxisId::SZ, -862.01},
        {AxisId::TX, -201.53},
        {AxisId::DX, -341.04}
    };
    const auto state = impl_->suite.motion->snapshot();
    double effSpeed = 10.0;
    double maxDist = 0.0;
    for (const auto &[ax, pos] : targets) {
        const auto cfg = impl_->suite.motion->axisConfig(ax);
        if (cfg.maxVelocity >= 0.01) {
            effSpeed = std::min(effSpeed, cfg.maxVelocity);
        }
        if (const auto *a = state.axis(ax)) {
            maxDist = std::max(maxDist, std::abs(pos - a->position));
        }
    }
    CommandRequest req{cmdId, "MOTION", "ct_init", {}};
    const auto budget = manualBudget(req, std::max(maxDist, 10.0), effSpeed);
    if (!budget.ok()) return budget;
    const auto res = impl_->suite.motion->moveAxesSimultaneous(targets, effSpeed, req);
    impl_->alarms.recordAudit(
        currentRole(), "Motion", "MOTION", {}, cmdId, "initializeCtPosition",
        res.ok() ? "FX300PositionInit (DZ=-863.31, SZ=-862.01, TX=-201.53, DX=-341.04 @ 10 mm/s)"
                 : res.error.message,
        res.ok());
    return res;
}

CommandResult DeviceManager::connectMotionOnly() {
    if(!impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::NotReady,"MOTION","connectMotionOnly","运动后端未配置"));
    const auto id=nextCommandId();
    auto r=impl_->suite.motion->connect();
    impl_->alarms.recordAudit(currentRole(),"Connect","MOTION",{},id,"connectMotionOnly",r.ok()?"Read-only initial connection":r.error.message,r.ok());
    if(r.ok()) {
        {std::lock_guard<std::mutex> l(impl_->mutex);if(impl_->state==SystemState::Unconfigured) impl_->state=SystemState::Idle;}
        if (impl_->suite.safety && impl_->suite.safety->snapshot().connection == ConnectionState::Connected) {
            std::lock_guard<std::mutex> lk(impl_->watchdogMutex);
            impl_->watchdogArmed = true;
        }
    }
    return r;
}

CommandResult DeviceManager::moveAxisRelative(AxisId axis,double delta,double speed) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess(toString(axis),"moveAxisRelative",id);
    if(!auth.ok()) return auth;
    if(!canManualMotionOperate() || !impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","moveAxisRelative","当前状态禁止手动移动"),id);
    CommandRequest req{id,toString(axis),"manual",{}};
    const auto budget=manualBudget(req,delta,speed);if(!budget.ok()) return budget;
    auto r=impl_->suite.motion->moveRelative(axis,delta,speed,req);
    impl_->alarms.recordAudit(currentRole(),"Motion",toString(axis),{},id,"moveRelative","delta="+std::to_string(delta),r.ok());return r;
}

CommandResult DeviceManager::disconnectMotionOnly() {
    const auto id=nextCommandId();const auto state=systemState();
    if(state!=SystemState::Idle && state!=SystemState::Unconfigured && state!=SystemState::FaultLocked)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION","disconnectMotionOnly","运行期间不能断开运动连接"),id);
    if(!impl_->suite.motion) return CommandResult::success(id);
    auto r=impl_->suite.motion->disconnect();
    impl_->alarms.recordAudit(currentRole(),"Disconnect","MOTION",{},id,"disconnectMotionOnly",r.ok()?"Disconnected":r.error.message,r.ok());return r;
}

CommandResult DeviceManager::moveTrModulo(double angleDeg,double speed) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("TR","moveTrModulo",id);
    if(!auth.ok()) return auth;
    if(!canManualMotionOperate() || !impl_->suite.motion) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"TR","moveTrModulo","当前状态禁止手动旋转"),id);
    CommandRequest req{id,"TR","manual",{}};
    // A shortest-path turn can span 180 degrees; the generic 10-second
    // command default is too short at the separately limited angular speed.
    const auto budget=manualBudget(req,180,speed);if(!budget.ok()) return budget;
    auto r=impl_->suite.motion->moveTrModulo(angleDeg,speed,req);
    impl_->alarms.recordAudit(currentRole(),"Motion","TR",{},id,"moveTrModulo","angleDeg="+std::to_string(angleDeg),r.ok());return r;
}

CommandResult DeviceManager::resetMotionFaults() {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("MOTION","resetMotionFaults",id);
    if(!auth.ok()) return auth;
    if(!impl_->suite.motion || !canManualMotionOperate()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","resetMotionFaults","当前自动扫描占用运动轴或系统锁定，禁止公共复位"),id);
    CommandRequest req{id,"MOTION","manual",{}};auto r=impl_->suite.motion->resetFault(req);
    impl_->alarms.recordAudit(currentRole(),"Motion","MOTION",{},id,"resetMotionFaults",r.ok()?"PLC global reset":r.error.message,r.ok());return r;
}

CommandResult DeviceManager::setManualSzDzCoupling(bool enabled) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("MOTION","setManualSzDzCoupling",id);
    if(!auth.ok()) return auth;
    if(!impl_->suite.motion || !canManualMotionOperate()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","setManualSzDzCoupling","当前自动扫描占用运动轴或系统锁定，禁止同步切换"),id);
    CommandRequest req{id,"MOTION","manual",{}};auto r=impl_->suite.motion->setManualSzDzCoupling(enabled,req);
    impl_->alarms.recordAudit(currentRole(),"Motion","MOTION",{},id,"setManualSzDzCoupling",enabled?"enable":"disable",r.ok());return r;
}

CommandResult DeviceManager::homeAxis(AxisId axis) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(axis), "homeAxis", cmdId);
    if (!authRes.ok()) return authRes;
    if (systemState() != SystemState::Idle || !impl_->suite.motion) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, toString(axis), "homeAxis",
                            "当前状态禁止回零操作"),
            cmdId);
    }
    CommandRequest req{cmdId, toString(axis), "manual", {}};
    const auto res = impl_->suite.motion->homeAxis(axis, req);
    impl_->alarms.recordAudit(currentRole(), "Motion", toString(axis), {}, cmdId,
                              "homeAxis", res.ok() ? "OK" : res.error.message,
                              res.ok());
    return res;
}

CommandResult DeviceManager::stopAllMotion() {
    if (!impl_->suite.motion) return CommandResult::success();
    return impl_->suite.motion->stopAll(false);
}

CommandResult DeviceManager::requestSwitchPair(
    PairId targetPair,
    bool confirmAbortRunningTask,
    const std::function<void(const std::string &reason)> &abortRunningTaskHook) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess("SwitchingCoordinator", "requestSwitchPair", cmdId);
    if (!authRes.ok()) return authRes;
    PairId previousPair{};
    std::uint64_t mySwitchEpoch = 0;
    std::function<void(const std::string &)> fallbackAbortHook;
    bool wasRunning = false;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::Switching) {
            // Step 2 / T04: Re-entrant switch requests must return Busy!
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator",
                                "requestSwitchPair", "组合切换正在执行中，拒绝重入请求"),
                cmdId);
        }
        if (impl_->state == SystemState::FaultLocked) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Interlock, "SwitchingCoordinator",
                                "requestSwitchPair",
                                "系统处于 FaultLocked 锁定状态，禁止切换组合"),
                cmdId);
        }
        if (impl_->activePair == targetPair && impl_->state == SystemState::Idle) {
            return CommandResult::success(cmdId);
        }
        wasRunning =
            (impl_->state == SystemState::Preparing ||
             impl_->state == SystemState::Acquiring ||
             impl_->state == SystemState::Maintenance);
        if (wasRunning && !confirmAbortRunningTask) {
            // Step 1 / T03: Unconfirmed switch while running produces ZERO hardware actions!
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator",
                                "requestSwitchPair",
                                "当前有任务正在运行，请确认中止当前任务后再切换组合"),
                cmdId);
        }

        // Step 2 & 3: Lock target, enter Switching, revoke active lease!
        previousPair = impl_->activePair;
        impl_->pendingPair = targetPair;
        impl_->currentLease.reset();
        impl_->manualXRayLeaseId = 0;
        impl_->manualXRayCoAttached = false;
        impl_->directCoLeaseId = 0;
        impl_->calibrationLeaseId = 0;
        impl_->state = SystemState::Switching;
        mySwitchEpoch = ++impl_->switchEpoch;
        ++impl_->epochCounter; // Invalidate old epoch immediately!
        fallbackAbortHook = impl_->abortActiveRunHook;
    }

    const int testDelay = impl_->switchDelayForTestMs.load();
    if (testDelay > 0) {
        std::this_thread::sleep_for(std::chrono::milliseconds(testDelay));
    }

    // #8: ALWAYS abort & wait for active scan even if caller omitted abortRunningTaskHook!
    const std::string abortMsg =
        std::string("Aborted due to pair switch to ") + toString(targetPair);
    if (abortRunningTaskHook) {
        abortRunningTaskHook(abortMsg);
    } else if (wasRunning && fallbackAbortHook) {
        fallbackAbortHook(abortMsg);
    }

    // Step 3 & 4: Stop both sources, stop motion, stop old detector, and verify ACTUAL feedback!
    const auto off600 = impl_->suite.s600 ? impl_->suite.s600->requestXRayOff(cmdId)
                                          : CommandResult::success();
    const auto off300 = impl_->suite.s300 ? impl_->suite.s300->requestXRayOff(cmdId)
                                          : CommandResult::success();
    const auto stopMot = impl_->suite.motion ? impl_->suite.motion->stopAll(false)
                                             : CommandResult::success();
    if (auto *oldDet = impl_->det(pairDetector(previousPair))) {
        (void)oldDet->stop(cmdId);
    }

    const bool s600ConfirmedOff =
        impl_->suite.s600 && impl_->suite.s600->snapshot().confirmedXRayOff();
    const bool s300ConfirmedOff =
        impl_->suite.s300 && impl_->suite.s300->snapshot().confirmedXRayOff();
    const bool motionConfirmedStopped =
        impl_->suite.motion && impl_->suite.motion->snapshot().allAxesStopped();
    const bool s600StopOk =
        off600.ok() ||
        (off600.error.category == ErrorCategory::PermissionDenied && s600ConfirmedOff);
    const bool s300StopOk =
        off300.ok() ||
        (off300.error.category == ErrorCategory::PermissionDenied && s300ConfirmedOff);

    if (!s600StopOk || !s300StopOk || !stopMot.ok() ||
        !s600ConfirmedOff || !s300ConfirmedOff || !motionConfirmedStopped) {
        // Step 4 / Section 7.2 / T04: Cannot verify safe hardware stop -> FaultLocked!
        const ErrorInfo lockErr = ErrorInfo::make(
            ErrorCategory::Unknown, "SwitchingCoordinator", "verifySafeStop",
            "组合切换期间无法核实双源关束或运动停止实际反馈，已进入 FaultLocked",
            704, true);
        impl_->enterFaultLocked(lockErr);
        impl_->alarms.recordAudit(currentRole(), "PairSwitch",
                                  toString(targetPair), {}, cmdId,
                                  "requestSwitchPair", lockErr.message, false);
        return CommandResult::failed(lockErr, cmdId);
    }

    // Step 6 & 7: Verify target pair device identities, readiness, geometry & calibration!
    auto *newSrc = impl_->src(pairSource(targetPair));
    auto *newDet = impl_->det(pairDetector(targetPair));
    const auto srcSnap = newSrc ? newSrc->snapshot() : SourceSnapshot{};
    const auto detSnap = newDet ? newDet->snapshot() : DetectorSnapshot{};
    const auto colSnap = impl_->suite.collimator
                             ? impl_->suite.collimator->snapshot()
                             : CollimatorSnapshot{};
    const auto fltSnap = impl_->suite.filter
                             ? impl_->suite.filter->snapshot()
                             : FilterSnapshot{};
    const auto prof = impl_->catalog.pairProfile(targetPair);

    ErrorInfo checkErr;
    if (!newSrc || srcSnap.connection != ConnectionState::Connected ||
        srcSnap.quality != DataQuality::Fresh) {
        checkErr = ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairSource(targetPair)),
            "SwitchCheck", "目标射线源未连接或状态无效");
    } else if (!newDet || detSnap.connection != ConnectionState::Connected ||
               detSnap.quality != DataQuality::Fresh) {
        checkErr = ErrorInfo::make(
            ErrorCategory::NotReady, toString(pairDetector(targetPair)),
            "SwitchCheck", "目标探测器未连接或状态无效");
    } else {
        if (pairSource(targetPair) == SourceId::S600) {
            if (srcSnap.actualFocus != prof.focalSpot) {
                CommandRequest r{cmdId, "S600", "switch", {}};
                const auto fr = newSrc->selectFocus(prof.focalSpot, r);
                if (!fr.ok()) checkErr = fr.error;
            }
            if (checkErr.ok() && impl_->suite.collimator) {
                CommandRequest r{cmdId, "COL600", "switch", {}};
                const auto cr = impl_->suite.collimator->setAperture(
                    prof.collimatorHorizMm, prof.collimatorVertMm, r);
                if (!cr.ok()) checkErr = cr.error;
            }
        } else if (impl_->suite.filter) {
            CommandRequest r{cmdId, "FILTER300", "switch", {}};
            const auto flr = impl_->suite.filter->selectSlot(prof.filterSlot, r);
            if (!flr.ok()) checkErr = flr.error;
        }

        if (checkErr.ok()) {
            const auto refreshedSrc = newSrc->snapshot();
            const auto refreshedCol = impl_->suite.collimator
                                          ? impl_->suite.collimator->snapshot()
                                          : colSnap;
            const auto refreshedFlt = impl_->suite.filter
                                          ? impl_->suite.filter->snapshot()
                                          : fltSnap;
            checkErr = impl_->catalog.verifyCompatibility(
                targetPair, refreshedSrc.identity.serialNumber,
                detSnap.identity.serialNumber, prof.detectorModeId,
                refreshedSrc.actualFocus, refreshedFlt.actualSlot,
                refreshedCol.actualHorizontalMm, refreshedCol.actualVerticalMm,
                prof.defaultKv);
        }
    }

    if (!checkErr.ok()) {
        // Section 7.2 / R02: Only return to Idle if we STILL own this switch transaction
        // and no concurrent FaultLocked/emergencyStop occurred while unlocked!
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            impl_->pendingPair.reset();
            if (impl_->state != SystemState::Switching || impl_->switchEpoch != mySwitchEpoch) {
                const ErrorInfo lockErr = ErrorInfo::make(
                    ErrorCategory::Interlock, "SwitchingCoordinator", "requestSwitchPair",
                    "组合切换期间触发安全锁定或状态变更，禁止覆盖 FaultLocked（R02）",
                    705, true);
                return CommandResult::failed(lockErr, cmdId);
            }
            impl_->state = SystemState::Idle;
        }
        impl_->alarms.raiseAlarm(AlarmSeverity::Warning, checkErr.deviceId, {},
                                 cmdId, checkErr.nativeCode,
                                 "切换至组合 " + std::string(toString(targetPair)) +
                                     " 预检未通过：" + checkErr.message);
        impl_->alarms.recordAudit(currentRole(), "PairSwitch",
                                  toString(targetPair), {}, cmdId,
                                  "requestSwitchPair", checkErr.message, false);
        return CommandResult::rejected(checkErr, cmdId);
    }

    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->pendingPair.reset();
        if (impl_->state != SystemState::Switching || impl_->switchEpoch != mySwitchEpoch) {
            const ErrorInfo lockErr = ErrorInfo::make(
                ErrorCategory::Interlock, "SwitchingCoordinator", "requestSwitchPair",
                "组合切换提交前触发安全锁定或状态变更，已拒绝提交并保持 FaultLocked（R02）",
                705, true);
            return CommandResult::failed(lockErr, cmdId);
        }
        impl_->activePair = targetPair;
        ++impl_->pairGen;
        ++impl_->epochCounter;
        impl_->state = SystemState::Idle;
    }
    impl_->alarms.recordAudit(currentRole(), "PairSwitch", toString(targetPair),
                              {}, cmdId, "requestSwitchPair",
                              "Switched cleanly without auto-emission", true);
    return CommandResult::success(cmdId);
}

CommandResult DeviceManager::resetDeviceFaultsAndRecover() {
    const auto cmdId = nextCommandId();
    CommandRequest req{cmdId, "SYSTEM", "reset", {}};

    if (impl_->suite.s600) {
        if (impl_->suite.s600->resetFault(req).ok())
            impl_->alarms.markDeviceFaultCleared("S600");
    }
    if (impl_->suite.s300) {
        if (impl_->suite.s300->resetFault(req).ok())
            impl_->alarms.markDeviceFaultCleared("S300");
    }
    if (impl_->suite.motion) {
        if (impl_->suite.motion->resetFault(req).ok()) {
            impl_->alarms.markDeviceFaultCleared("MOTION");
            for (const auto ax : kAllAxes)
                impl_->alarms.markDeviceFaultCleared(toString(ax));
        }
    }
    if (impl_->suite.collimator) {
        if (impl_->suite.collimator->resetFault(req).ok())
            impl_->alarms.markDeviceFaultCleared("COL600");
    }
    if (impl_->suite.filter) {
        if (impl_->suite.filter->resetFault(req).ok())
            impl_->alarms.markDeviceFaultCleared("FILTER300");
    }

    const auto gateErr = evaluateRuntimeSafetyGate();
    if (!gateErr.ok()) {
        impl_->alarms.recordAudit(currentRole(), "FaultReset", "SYSTEM", {},
                                  cmdId, "resetDeviceFaultsAndRecover",
                                  gateErr.message, false);
        return CommandResult::failed(gateErr, cmdId);
    }

    const bool s600Off = !impl_->suite.s600 || impl_->suite.s600->snapshot().confirmedXRayOff();
    const bool s300Off = !impl_->suite.s300 || impl_->suite.s300->snapshot().confirmedXRayOff();
    const bool motStop = !impl_->suite.motion || impl_->suite.motion->snapshot().allAxesStopped();
    if (!s600Off || !s300Off || !motStop) {
        return CommandResult::failed(
            ErrorInfo::make(ErrorCategory::NotReady, "SYSTEM", "recover",
                            "仍无法确认双源关束与全轴静止，保持 FaultLocked"),
            cmdId);
    }

    impl_->alarms.markDeviceFaultCleared("SAFETY");
    impl_->alarms.markDeviceFaultCleared("SYSTEM");
    impl_->alarms.markDeviceFaultCleared("SwitchingCoordinator");
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        if (impl_->state == SystemState::FaultLocked) {
            impl_->state = SystemState::Idle;
        }
    }
    impl_->alarms.recordAudit(currentRole(), "FaultReset", "SYSTEM", {}, cmdId,
                              "resetDeviceFaultsAndRecover",
                              "Recovered to Idle after hardware verification", true);
    return CommandResult::success(cmdId);
}

ErrorInfo DeviceManager::evaluateRuntimeSafetyGate(
    std::chrono::milliseconds maxStaleAge) const {
    const auto lease = activeLease();
    const bool requireSource = !lease.has_value() || lease->allowXRay;
    const bool requireDetector = !lease.has_value() || lease->allowDetector;
    const bool allowXRay = lease.has_value() && lease->allowXRay;
    return evaluateRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
}

ErrorInfo DeviceManager::evaluateRuntimeSafetyGateScoped(
    std::chrono::milliseconds maxStaleAge,
    bool requireSource,
    bool requireDetector,
    bool allowXRay) const {
    auto isTimestampStale = [&](SteadyClock::time_point tp) -> bool {
        if (maxStaleAge.count() <= 0) return false;
        if (tp == SteadyClock::time_point{}) return true;
        const auto now = SteadyClock::now();
        return now > tp && (now - tp) > maxStaleAge;
    };

    if (!impl_->suite.safety) {
        return ErrorInfo::make(ErrorCategory::Interlock, "SAFETY", "SafetyGate",
                               "安全联锁监测器未接入");
    }
    const auto safeSnap = impl_->suite.safety->snapshot();
    if (!safeSnap.allClear()) {
        if (safeSnap.connection != ConnectionState::Connected && !safeSnap.lastError.ok()) {
            return safeSnap.lastError;
        }
        if (safeSnap.quality != DataQuality::Fresh) {
            return safeSnap.lastError.ok()
                       ? ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                                         "SafetyGate", "安全联锁状态快照已过期或未知")
                       : ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                                         safeSnap.lastError.operation, safeSnap.lastError.message,
                                         safeSnap.lastError.nativeCode, safeSnap.lastError.requiresFieldAttention);
        }
        return safeSnap.lastError.ok()
                   ? ErrorInfo::make(ErrorCategory::Interlock, "SAFETY",
                                     "SafetyGate", "安全联锁未通过或已断开")
                   : safeSnap.lastError;
    }
    if (isTimestampStale(safeSnap.updatedAt)) {
        return ErrorInfo::make(ErrorCategory::StaleSnapshot, "SAFETY",
                               "SafetyGate", "安全联锁状态时间戳超过允许最大新鲜度");
    }

    // T06: Verify active source & active detector connection and snapshot freshness!
    const PairId curPair = activePair();
    if (auto *actSrc = impl_->src(pairSource(curPair))) {
        const auto sSnap = actSrc->snapshot();
        if (!sSnap.identity.simulated && sSnap.xrayActualOn.value_or(false) &&
            !Impl::realSourceInterlockPermitted(sSnap, safeSnap)) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(pairSource(curPair)),
                "MixedModeLiveEmission",
                sSnap.allowTubeInterlockWithoutSafetyIo
                    ? "检测到真实射线源本体联锁/真空/冷却异常下仍在出束！立即执行紧急关束锁定（R01-TubeInterlock）"
                    : "检测到真实射线源在模拟安全联锁下出束！立即执行紧急关束锁定（R01）",
                901, true);
        }
        if (!allowXRay) {
            if (sSnap.xrayActualOn.value_or(false)) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(curPair)),
                    "ActiveRogueEmissionGuard",
                    "检测到活动射线源在无出束授权状态下异常出束！立即执行紧急关束并锁定",
                    921, true);
            }
            if (sSnap.connection == ConnectionState::Faulted) {
                return ErrorInfo::make(
                    ErrorCategory::HardwareFault, toString(pairSource(curPair)),
                    "ActiveSourceFaulted",
                    "当前活动射线源处于故障状态且关束状态未确认",
                    922, true);
            }
        }
        if (requireSource || sSnap.connection != ConnectionState::Disconnected) {
            if (sSnap.connection != ConnectionState::Connected) {
                if (requireSource) {
                    return ErrorInfo::make(ErrorCategory::NotReady,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceHealth",
                                           "当前活动射线源未连接");
                }
            } else {
                if (sSnap.quality != DataQuality::Fresh || isTimestampStale(sSnap.updatedAt)) {
                    return ErrorInfo::make(ErrorCategory::StaleSnapshot,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceHealth",
                                           "当前活动射线源状态快照已过期（Stale/Unknown）");
                }
                if (!allowXRay && !sSnap.confirmedXRayOff()) {
                    return ErrorInfo::make(
                        ErrorCategory::Interlock, toString(pairSource(curPair)),
                        "ActiveSourceUnconfirmedOff",
                        "活动射线源在非出束状态下关束反馈未知，无法确认安全关束",
                        922, true);
                }
                if (sSnap.isLockingXray) {
                    return ErrorInfo::make(ErrorCategory::HardwareFault,
                                           toString(pairSource(curPair)),
                                           "FlashoverLock",
                                           "当前活动射线源处于飞弧/高压锁定状态（IsLockingXray）");
                }
            }
        }
    }
    if (requireDetector) {
        if (auto *actDet = impl_->det(pairDetector(curPair))) {
            const auto dSnap = actDet->snapshot();
            if (dSnap.connection != ConnectionState::Connected) {
                return ErrorInfo::make(ErrorCategory::NotReady,
                                       toString(pairDetector(curPair)),
                                       "ActiveDetectorHealth",
                                       "当前活动探测器未连接");
            }
            if (dSnap.quality != DataQuality::Fresh || isTimestampStale(dSnap.updatedAt)) {
                return ErrorInfo::make(ErrorCategory::StaleSnapshot,
                                       toString(pairDetector(curPair)),
                                       "ActiveDetectorHealth",
                                       "当前活动探测器状态快照已过期（Stale/Unknown）");
            }
        }
    }

    // T21 / P1-05: Detect unauthorized emission OR unconfirmed OFF state on the INACTIVE source!
    const SourceId inactiveId =
        pairSource(curPair) == SourceId::S600 ? SourceId::S300 : SourceId::S600;
    if (auto *inact = impl_->src(inactiveId)) {
        const auto inactSnap = inact->snapshot();
        if (inactSnap.xrayActualOn.value_or(false)) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(inactiveId),
                "RogueEmissionGuard",
                "检测到非活动射线源异常出束！立即执行双源紧急关束并锁定（T21）",
                921, true);
        }
        if (inactSnap.connection != ConnectionState::Disconnected &&
            !inactSnap.confirmedXRayOff()) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(inactiveId),
                "InactiveSourceUnconfirmedOff",
                "非活动射线源关束状态未知或已过期，无法确认安全关束（P1-05）",
                922, true);
        }
    }
    return ErrorInfo::none();
}

ErrorInfo DeviceManager::checkRuntimeSafetyGate(
    std::chrono::milliseconds maxStaleAge) {
    const auto lease = activeLease();
    const bool requireSource = !lease.has_value() || lease->allowXRay;
    const bool requireDetector = !lease.has_value() || lease->allowDetector;
    const bool allowXRay = lease.has_value() && lease->allowXRay;
    return checkRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
}

ErrorInfo DeviceManager::checkRuntimeSafetyGateScoped(
    std::chrono::milliseconds maxStaleAge,
    bool requireSource,
    bool requireDetector,
    bool allowXRay) {
    const auto err = evaluateRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
    if (!err.ok()) {
        const auto st = systemState();
        const bool activeState =
            (st == SystemState::Preparing || st == SystemState::Acquiring ||
             st == SystemState::Maintenance || st == SystemState::Stopping);
        const bool criticalHazard =
            (err.category == ErrorCategory::Interlock ||
             err.category == ErrorCategory::StaleSnapshot ||
             err.category == ErrorCategory::HardwareFault);
        if (st != SystemState::FaultLocked && (activeState || criticalHazard)) {
            (void)emergencyStopAll(err.message);
        }
    }
    return err;
}

void DeviceManager::setEmergencyAbortHook(
    std::function<void(const ErrorInfo &)> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->emergencyHook = std::move(hook);
}

void DeviceManager::setAbortActiveRunHook(
    std::function<void(const std::string &)> hook) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->abortActiveRunHook = std::move(hook);
}

void DeviceManager::setSwitchDelayForTestMs(int delayMs) {
    impl_->switchDelayForTestMs = delayMs;
}

void DeviceManager::forceSystemStateForCoordinator(SystemState state) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state != SystemState::FaultLocked &&
        impl_->state != SystemState::Switching) {
        impl_->state = state;
    }
}

} // namespace ct::acq
