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
    bool calibrationIsGain = false;
    std::string userId = "operator";
    UserRole role = UserRole::Operator;
    bool sessionLocked = false;
    std::function<void(const ErrorInfo &)> emergencyHook;
    std::function<void(const std::string &)> abortActiveRunHook;
    std::atomic<int> switchDelayForTestMs{0};
    std::map<std::string, std::shared_ptr<IDetector>> pluginDetectors;

    // Independent safety watchdog thread (not dependent on UI timers!)
    std::atomic<bool> emergencyStopInFlight{false};
    std::mutex emergencyStopMutex;
    std::shared_future<EmergencyStopSummary> activeEmergencyStopFuture;
    std::atomic<bool> shutdownGateActive{false};
    std::atomic<bool> autoCalCancelRequested{false};
    bool s300EverConnected = false;
    bool s600EverConnected = false;
    bool s300CleanDisconnect = true;
    bool s600CleanDisconnect = true;
    bool motionEverConnected = false;
    bool motionCleanDisconnect = true;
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

    void markSourceConnectedLocked(SourceId id) {
        if (id == SourceId::S600) {
            s600EverConnected = true;
            s600CleanDisconnect = false;
        } else {
            s300EverConnected = true;
            s300CleanDisconnect = false;
        }
    }

    void markSourceCleanlyDisconnectedLocked(SourceId id) {
        if (id == SourceId::S600) {
            s600CleanDisconnect = true;
        } else {
            s300CleanDisconnect = true;
        }
    }

    // A2: Only sources that were NEVER connected or explicitly disconnected after confirmed
    // X-ray OFF may be treated as cleanly offline; mid-session unexpected disconnect is NEVER safeOff!
    bool isSourceCleanlyOffline(SourceId id, const SourceSnapshot &snap) const {
        if (snap.connection != ConnectionState::Disconnected) return false;
        std::lock_guard<std::mutex> lock(mutex);
        return id == SourceId::S600
                   ? (!s600EverConnected || s600CleanDisconnect)
                   : (!s300EverConnected || s300CleanDisconnect);
    }

    void markMotionConnectedLocked() {
        motionEverConnected = true;
        motionCleanDisconnect = false;
    }

    void markMotionCleanlyDisconnectedLocked() {
        motionCleanDisconnect = true;
    }

    // P0-3: Only unconfigured/never-connected motion or explicitly disconnected stationary PLC
    // may be treated as cleanly offline. Mid-session PLC communication loss is NEVER confirmed stopped!
    bool isMotionCleanlyOffline(const MotionSnapshot &snap) const {
        if (snap.connection != ConnectionState::Disconnected) return false;
        std::lock_guard<std::mutex> lock(mutex);
        return !motionEverConnected || motionCleanDisconnect;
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

    bool idleDoorOpen(const InterlockSnapshot &snap, SystemState st) const {
        if (st != SystemState::Idle || snap.identity.simulated ||
            snap.connection != ConnectionState::Connected || snap.quality != DataQuality::Fresh ||
            !snap.emergencyStopReleased || snap.lastError.operation != "DoorInterlock" ||
            snap.doorClosedAndLocked || !suite.motion)
            return false;
        const auto motion = suite.motion->snapshot();
        return motion.allAxesStopped() && motion.plcSafety.doorClosed.fresh() &&
               !*motion.plcSafety.doorClosed.value && motion.plcSafety.emergencyStopReleased.normal() &&
               motion.plcSafety.emergencyLimitReleased.normal() &&
               (!suite.s600 || suite.s600->snapshot().confirmedXRayOff()) &&
               (!suite.s300 || suite.s300->snapshot().confirmedXRayOff());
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
                const auto st = systemState();
                // On real PLC hardware while Idle with confirmed beam-off and all axes stopped,
                // opening the shielding door to load/unload a sample blocks new starts without
                // latching FaultLocked. Real E-Stop or any active emission/motion ALWAYS trips immediately.
                if (impl_->idleDoorOpen(snap, st)) {
                    return;
                }
                const ErrorInfo err = snap.lastError.ok()
                    ? ErrorInfo::make(ErrorCategory::Interlock, "SAFETY",
                                      "InterlockTrip", "安全联锁状态失效或过期",
                                      900, true)
                    : snap.lastError;
                (void)emergencyStopAll(err.message);
            }
        });
    }

    auto beamAdmissionExec = [this](const DeviceLease &lease,
                                    const std::function<void()> &submitNonBlocking) -> ErrorInfo {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        const ErrorInfo err = verifyLeaseActiveLocked(lease, /*requireXRay=*/true);
        if (!err.ok()) {
            return err;
        }
        if (submitNonBlocking) {
            submitNonBlocking();
        }
        return ErrorInfo::none();
    };
    if (impl_->suite.s300) {
        impl_->suite.s300->setBeamAdmissionExecutor(beamAdmissionExec);
    }
    if (impl_->suite.s600) {
        impl_->suite.s600->setBeamAdmissionExecutor(beamAdmissionExec);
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
                pollWatchdogSafetyGate();
            }
        }
    });
}

DeviceManager::~DeviceManager() {
    if (impl_) {
        // Clear external source admission executors and safety callback FIRST so no new
        // events or beam-ON admissions enter DeviceManager during teardown (P1-04 / R10).
        if (impl_->suite.s300) {
            impl_->suite.s300->setBeamAdmissionExecutor({});
        }
        if (impl_->suite.s600) {
            impl_->suite.s600->setBeamAdmissionExecutor({});
        }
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
    if (impl_->suite.s300) {
        const auto r = impl_->suite.s300->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markSourceConnectedLocked(SourceId::S300);
        }
        tryConn("S300", r);
    }
    if (impl_->suite.s600) {
        const auto r = impl_->suite.s600->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markSourceConnectedLocked(SourceId::S600);
        }
        tryConn("S600", r);
    }
    if (impl_->suite.d4343) tryConn("D4343", impl_->suite.d4343->connect());
    if (impl_->suite.dline) tryConn("DLINE", impl_->suite.dline->connect());
    if (impl_->suite.motion) {
        const auto r = impl_->suite.motion->connect();
        if (r.ok()) {
            std::lock_guard<std::mutex> lk(impl_->mutex);
            impl_->markMotionConnectedLocked();
        }
        tryConn("MOTION", r);
    }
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
                   [&]() {
                       const auto r = impl_->suite.s300->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markSourceConnectedLocked(SourceId::S300);
                       }
                       return r;
                   });
    }
    if (impl_->suite.s600) {
        trySimConn("S600", impl_->suite.s600->snapshot().identity.simulated,
                   [&]() {
                       const auto r = impl_->suite.s600->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markSourceConnectedLocked(SourceId::S600);
                       }
                       return r;
                   });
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
                   [&]() {
                       const auto r = impl_->suite.motion->connect();
                       if (r.ok()) {
                           std::lock_guard<std::mutex> lk(impl_->mutex);
                           impl_->markMotionConnectedLocked();
                       }
                       return r;
                   });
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
    // Communication recovery never clears the safety latch.
    if (st != SystemState::Unconfigured && st != SystemState::Idle && st != SystemState::FaultLocked) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectSource",
            "设备任务尚未结束，请停止当前任务后重连射线源"), cmdId);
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
        impl_->markSourceConnectedLocked(id);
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
    const bool wasConfirmedOff = snap.confirmedXRayOff() ||
                                 impl_->isSourceCleanlyOffline(id, snap);
    const auto res = src->disconnect();
    if (res.ok() && wasConfirmedOff) {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        impl_->markSourceCleanlyDisconnectedLocked(id);
    }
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
    syncDetectorCalibrationLease(id);
    const auto cmdId = nextCommandId();
    const auto st = systemState();
    // Communication recovery never clears the safety latch.
    if (st != SystemState::Unconfigured && st != SystemState::Idle && st != SystemState::FaultLocked) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, toString(id), "connectDetector",
            "设备任务尚未结束，请停止当前任务后重连探测器"), cmdId);
    }
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "connectDetector",
            "探测器实例未注册"), cmdId);
    }
    const auto before = det->snapshot();
    if (before.acquiring || before.calibrating || before.connection == ConnectionState::Connecting)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy, toString(id), "connectDetector", "探测器仍在运行或连接中"), cmdId);
    if (before.connection == ConnectionState::Faulted) {
        const auto closed = det->disconnect();
        if (!closed.ok() && det->snapshot().connection != ConnectionState::Disconnected) return closed;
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
        impl_->calibrationIsGain = gainCalibration;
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
    impl_->autoCalCancelRequested.store(true, std::memory_order_release);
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

CommandResult DeviceManager::runAutoDetectorCalibration(
    DetectorId id,
    bool doOffset,
    bool doGain,
    bool doDefect,
    int frameCount,
    const std::function<bool()> &isCanceled) {
    const auto cmdId = nextCommandId();
    const auto authRes = impl_->requireEngineerAccess(toString(id), "runAutoDetectorCalibration", cmdId);
    if (!authRes.ok()) return authRes;
    auto *det = impl_->det(id);
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, toString(id), "runAutoDetectorCalibration",
            "探测器实例未注册"), cmdId);
    }
    impl_->autoCalCancelRequested.store(false, std::memory_order_release);
    const auto sid = pairSource(activePair());
    auto canceled = [&]() {
        return impl_->autoCalCancelRequested.load(std::memory_order_acquire) ||
               systemState() == SystemState::FaultLocked ||
               (isCanceled && isCanceled());
    };
    const int frames = std::max(1, frameCount);

    if (doOffset) {
        const auto offStart = startDetectorCalibration(id, false, frames);
        if (!offStart.ok()) return offStart;
        CommandResult offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
        for (;;) {
            if (canceled()) {
                (void)cancelDetectorCalibration(id);
                offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
                break;
            }
            const auto snap = det->snapshot();
            const auto st = snap.calibrationProgress.stage;
            if (snap.connection != ConnectionState::Connected || snap.quality != DataQuality::Fresh) {
                (void)cancelDetectorCalibration(id);
                offRes = CommandResult::failed(ErrorInfo::make(
                    ErrorCategory::Transport, toString(id), "offsetCalibration",
                    "校正中断，探测器反馈无效"), cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Completed) {
                offRes = CommandResult::success(cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Failed) {
                offRes = CommandResult::failed(
                    snap.lastError.ok()
                        ? ErrorInfo::make(ErrorCategory::HardwareFault, toString(id),
                                          "offsetCalibration", "探测器暗场校准失败")
                        : snap.lastError,
                    cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::Canceled || !snap.calibrating) {
                offRes = CommandResult::canceled(toString(id), "offsetCalibration", cmdId);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        syncDetectorCalibrationLease(id);
        if (!offRes.ok()) return offRes;
    }

    if (doGain || doDefect) {
        const auto gainStart = startDetectorCalibration(id, true, frames);
        if (!gainStart.ok()) return gainStart;
        bool turnedBeamOn = false;
        bool confirmedBeamOff = false;
        CommandResult gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
        for (;;) {
            if (canceled()) {
                (void)cancelDetectorCalibration(id);
                gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
                break;
            }
            const auto snap = det->snapshot();
            const auto st = snap.calibrationProgress.stage;
            if (snap.connection != ConnectionState::Connected || snap.quality != DataQuality::Fresh) {
                gainRes = CommandResult::failed(ErrorInfo::make(
                    ErrorCategory::Transport, toString(id), "gainCalibration",
                    "校正中断，探测器反馈无效"), cmdId);
                break;
            }
            if (st == DetectorCalibrationStage::AwaitingXRayOn && !turnedBeamOn) {
                const auto onRes = manualSourceXRayOn(sid);
                if (!onRes.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = onRes;
                    break;
                }
                turnedBeamOn = true;
                const auto cfmOn = confirmDetectorCalibrationXRay(id, true);
                if (!cfmOn.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = cfmOn;
                    break;
                }
            } else if (st == DetectorCalibrationStage::AwaitingXRayOff && !confirmedBeamOff) {
                if (turnedBeamOn) {
                    const auto off = manualSourceXRayOff(sid);
                    if (!off.ok()) {
                        gainRes = off;
                        break;
                    }
                    turnedBeamOn = false;
                }
                confirmedBeamOff = true;
                const auto cfmOff = confirmDetectorCalibrationXRay(id, false);
                if (!cfmOff.ok()) {
                    (void)cancelDetectorCalibration(id);
                    gainRes = cfmOff;
                    break;
                }
            } else if (st == DetectorCalibrationStage::Completed) {
                gainRes = CommandResult::success(cmdId);
                break;
            } else if (st == DetectorCalibrationStage::Failed) {
                gainRes = CommandResult::failed(
                    snap.lastError.ok()
                        ? ErrorInfo::make(ErrorCategory::HardwareFault, toString(id),
                                          "gainCalibration", "增益/坏点校准失败")
                        : snap.lastError,
                    cmdId);
                break;
            } else if (st == DetectorCalibrationStage::Canceled || !snap.calibrating) {
                gainRes = CommandResult::canceled(toString(id), "gainCalibration", cmdId);
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
        if (turnedBeamOn) {
            const auto off = manualSourceXRayOff(sid);
            if (!off.ok()) gainRes = off;
        }
        if (!gainRes.ok() && det->snapshot().calibrating) {
            (void)cancelDetectorCalibration(id);
        }
        syncDetectorCalibrationLease(id);
        if (!gainRes.ok()) return gainRes;
    }

    const auto cur = det->snapshot().activeConfig;
    return setDetectorCorrections(
        id,
        cur.enableOffsetCorr || doOffset,
        cur.enableGainCorr || doGain,
        cur.enableDefectCorr || doDefect);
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
        bool wasGainCal = false;
        PairId curPair = PairId::P300_AREA;
        {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            if (impl_->calibrationLeaseId != leaseId) return;
            impl_->calibrationLeaseId = 0;
            wasGainCal = impl_->calibrationIsGain;
            impl_->calibrationIsGain = false;
            curPair = impl_->activePair;
        }
        releaseLease(leaseId, SystemState::Idle);
        const bool ok = snap.connection == ConnectionState::Connected &&
                        snap.quality == DataQuality::Fresh &&
                        snap.calibrationProgress.stage == DetectorCalibrationStage::Completed;
        if (ok && pairDetector(curPair) == id) {
            int liveFilterSlot = 0;
            if (impl_->suite.filter && pairSource(curPair) == SourceId::S300) {
                const auto fs = impl_->suite.filter->snapshot();
                if (fs.connection == ConnectionState::Connected &&
                    fs.quality == DataQuality::Fresh && fs.actualSlot > 0) {
                    liveFilterSlot = fs.actualSlot;
                }
            }
            std::string srcSerial;
            double refKv = 0.0;
            if (auto *s = impl_->src(pairSource(curPair))) {
                const auto ss = s->snapshot();
                srcSerial = ss.identity.serialNumber;
                refKv = ss.demandKv > 0.0 ? ss.demandKv : ss.actualKv;
            }
            impl_->catalog.recordDetectorCalibrationResult(
                curPair, srcSerial, snap.identity.serialNumber,
                snap.selectedModeId, liveFilterSlot, wasGainCal, refKv);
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

CommandResult DeviceManager::saveDetectorImageProfile(const std::string &key,
                                                      const DetectorImageProfile &profile) {
    const auto cmdId = nextCommandId();
    // N6: Changing shared detector orientation/ROI modifies all downstream DR/CT geometry;
    // require unlocked Engineer/Admin role and record an audit trail.
    const auto authRes = impl_->requireEngineerAccess("D4343", "saveImageProfile", cmdId);
    if (!authRes.ok()) return authRes;
    const auto st = systemState();
    if (st != SystemState::Idle && st != SystemState::Unconfigured) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "D4343", "saveImageProfile",
            "请先停止当前采集或校准任务后再修改探测器方向与选区"), cmdId);
    }
    auto *det = impl_->suite.d4343;
    if (!det) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::NotReady, "D4343", "saveImageProfile",
            "探测器实例未注册"), cmdId);
    }
    if (det->snapshot().calibrating || det->snapshot().acquiring) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::Busy, "D4343", "saveImageProfile",
            "探测器正在采集或校准中，禁止修改图像方向与选区"), cmdId);
    }
    if (!det->saveImageProfile(key, profile)) {
        const auto err = ErrorInfo::make(
            ErrorCategory::Storage, "D4343", "saveImageProfile",
            "保存探测器图像方向/选区失败，请核对探测器标识、选区边界与配置目录权限");
        impl_->alarms.recordAudit(currentRole(), "DetectorConfig", "D4343", {}, cmdId,
                                  "saveImageProfile", err.message, false);
        return CommandResult::failed(err, cmdId);
    }
    impl_->alarms.recordAudit(currentRole(), "DetectorConfig", "D4343", {}, cmdId,
                              "saveImageProfile",
                              "key=" + key + " turns=" + std::to_string(profile.turns) +
                                  " flipX=" + std::to_string(profile.flipX ? 1 : 0) +
                                  " flipY=" + std::to_string(profile.flipY ? 1 : 0) +
                                  " regions=" + std::to_string(profile.regions.size()),
                              true);
    return CommandResult::success(cmdId);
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

std::uint64_t DeviceManager::switchGeneration() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->switchEpoch;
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
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Busy, "SYSTEM", "acquireLease",
                            "软件正在执行安全退出，禁止启动新采集、出束或运动任务"),
            cmdId);
    }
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
        coLease.switchGeneration = impl_->switchEpoch;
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
    lease.switchGeneration = impl_->switchEpoch;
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
        promoted.switchGeneration = impl_->switchEpoch;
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
        promoted.switchGeneration = impl_->switchEpoch;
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

ErrorInfo DeviceManager::verifyLeaseActive(const DeviceLease &lease, bool requireXRay) const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return verifyLeaseActiveLocked(lease, requireXRay);
}

ErrorInfo DeviceManager::verifyLeaseActiveLocked(const DeviceLease &lease, bool requireXRay) const {
    if (!lease.valid()) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "无效的设备租约");
    }
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return ErrorInfo::make(ErrorCategory::Busy, "SYSTEM", "verifyLeaseActive",
                               "软件正在执行安全退出，当前租约已失效");
    }
    if (impl_->state == SystemState::FaultLocked) {
        return ErrorInfo::make(ErrorCategory::Interlock, "SYSTEM", "verifyLeaseActive",
                               "系统处于 FaultLocked 安全锁定状态");
    }
    if (impl_->state == SystemState::Switching) {
        return ErrorInfo::make(ErrorCategory::Busy, "SwitchingCoordinator", "verifyLeaseActive",
                               "系统正在切换组合，当前任务租约已失效");
    }
    if (impl_->state == SystemState::Unconfigured || impl_->state == SystemState::Stopping) {
        return ErrorInfo::make(ErrorCategory::NotReady, "SYSTEM", "verifyLeaseActive",
                               "系统当前未处于可运行状态");
    }
    if (impl_->switchEpoch != lease.switchGeneration ||
        impl_->pairGen != lease.pairGeneration ||
        impl_->activePair != lease.pair) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SwitchingCoordinator", "verifyLeaseActive",
                               "设备组合或切换代次已变更，旧任务租约已失效");
    }
    if (!impl_->currentLease.has_value() ||
        impl_->currentLease->leaseId != lease.leaseId ||
        impl_->currentLease->pairGeneration != lease.pairGeneration ||
        impl_->currentLease->switchGeneration != lease.switchGeneration ||
        impl_->currentLease->pair != lease.pair) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "当前任务租约已被撤销或替换");
    }
    if (requireXRay && !impl_->currentLease->allowXRay) {
        return ErrorInfo::make(ErrorCategory::LeaseConflict, "SYSTEM", "verifyLeaseActive",
                               "当前任务租约不具备出束授权");
    }
    return ErrorInfo::none();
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
    CommandResult offRes = CommandResult::success();
    if (!src->snapshot().confirmedXRayOff()) {
        offRes = src->requestXRayOff(nextCommandId());
    }
    const bool confirmedOff = src->snapshot().confirmedXRayOff();
    const bool okOff = offRes.ok() ||
                       (offRes.error.category == ErrorCategory::PermissionDenied && confirmedOff);
    if (!okOff || !confirmedOff) {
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
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, toString(id),
                            "manualSourceXRayOn",
                            "软件正在执行安全退出流程，禁止启动手动出束（P0-4）"),
            cmdId);
    }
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
            if (impl_->shutdownGateActive.load(std::memory_order_acquire) ||
                !impl_->currentLease.has_value() ||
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
    const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(id, snap);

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
    for (const auto sid : {SourceId::S600, SourceId::S300}) {
        auto *s = impl_->src(sid);
        if (!s) continue;
        const auto r = s->requestXRayOff(cmdId);
        const auto snap = s->snapshot();
        const bool readOnlyAlreadyOff =
            !r.ok() && r.error.category == ErrorCategory::PermissionDenied &&
            snap.confirmedXRayOff();
        const bool stepOk = r.ok() || readOnlyAlreadyOff;
        const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(sid, snap);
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
    return emergencyStopAllDetailed(reason).overall;
}

EmergencyStopSummary DeviceManager::emergencyStopAllDetailed(const std::string &reason) {
    const auto cmdId = nextCommandId();
    // P0-2 & Round 6 P0: Coalesce concurrent E-Stop callers onto ONE shared_future<EmergencyStopSummary>
    // preserving per-subsystem confirmation truth (sources, motion, detectors) so concurrent callers
    // never return premature success and multi-device failures never misreport a disconnected subsystem
    // as confirmed stopped!
    std::shared_ptr<std::promise<EmergencyStopSummary>> ownPromise;
    std::shared_future<EmergencyStopSummary> waitFuture;
    {
        std::lock_guard<std::mutex> lk(impl_->emergencyStopMutex);
        if (impl_->activeEmergencyStopFuture.valid()) {
            waitFuture = impl_->activeEmergencyStopFuture;
        } else {
            ownPromise = std::make_shared<std::promise<EmergencyStopSummary>>();
            impl_->activeEmergencyStopFuture = ownPromise->get_future().share();
            impl_->emergencyStopInFlight.store(true, std::memory_order_release);
        }
    }
    if (waitFuture.valid()) {
        return waitFuture.get();
    }

    EmergencyStopSummary finalSummary;
    finalSummary.overall = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "SYSTEM", "emergencyStopAll",
                        "急停执行异常中断", 999, true),
        cmdId);
    struct InFlightPublisher {
        Impl *impl;
        std::shared_ptr<std::promise<EmergencyStopSummary>> promise;
        EmergencyStopSummary *summary;
        ~InFlightPublisher() {
            {
                std::lock_guard<std::mutex> lk(impl->emergencyStopMutex);
                impl->activeEmergencyStopFuture = {};
                impl->emergencyStopInFlight.store(false, std::memory_order_release);
            }
            if (promise) {
                promise->set_value(*summary);
            }
        }
    } publisher{impl_.get(), ownPromise, &finalSummary};

    std::function<void(const ErrorInfo &)> hook;
    const ErrorInfo err = ErrorInfo::make(
        ErrorCategory::Interlock, "SYSTEM", "emergencyStopAll", reason, 999, true);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        hook = impl_->emergencyHook;
    }
    impl_->autoCalCancelRequested.store(true, std::memory_order_release);
    impl_->enterFaultLocked(err);
    // Notify active acquisition thread FIRST so it stops issuing commands before
    // blocking hardware stop RPCs complete (P1-06), then stop all devices in parallel
    // and verify EVERY device stop result (A4 / Round 6 P0).
    if (hook) hook(err);
    enum class SubsystemKind { Source, Motion, Detector };
    struct StopOutcome {
        SubsystemKind kind;
        std::string device;
        CommandResult result;
    };
    std::vector<std::future<StopOutcome>> stopJobs;
    auto pushSourceStop = [&](SourceId sid, IXRaySource *s) {
        if (!s) return;
        stopJobs.push_back(std::async(std::launch::async, [this, sid, s, cmdId]() -> StopOutcome {
            const auto r = s->requestXRayOff(cmdId);
            const auto snap = s->snapshot();
            const bool readOnlyOff =
                !r.ok() && r.error.category == ErrorCategory::PermissionDenied &&
                snap.confirmedXRayOff();
            const bool safeOff = snap.confirmedXRayOff() || impl_->isSourceCleanlyOffline(sid, snap);
            if ((r.ok() || readOnlyOff) && safeOff) {
                return {SubsystemKind::Source, toString(sid), CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !r.ok() && !readOnlyOff
                ? r.error
                : ErrorInfo::make(ErrorCategory::Unknown, toString(sid), "emergencyStopAll",
                                  "急停未能确认射线源已实际关束（A4/R03）", 903, true);
            return {SubsystemKind::Source, toString(sid), CommandResult::failed(failErr, cmdId)};
        }));
    };
    pushSourceStop(SourceId::S600, impl_->suite.s600);
    pushSourceStop(SourceId::S300, impl_->suite.s300);

    if (impl_->suite.motion) {
        stopJobs.push_back(std::async(std::launch::async, [this, m = impl_->suite.motion, cmdId]() -> StopOutcome {
            const auto before = m->snapshot();
            // P0-3: Only unconfigured/never-connected or cleanly-disconnected PLC may skip stopAll.
            // Mid-session PLC communication loss MUST NOT be treated as confirmed stopped!
            if (impl_->isMotionCleanlyOffline(before)) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::success(cmdId)};
            }
            if (before.connection == ConnectionState::Disconnected) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::failed(
                    ErrorInfo::make(ErrorCategory::Transport, "MOTION", "emergencyStopAll",
                                    "PLC 在运行期间失联，缺少新鲜静止反馈，无法确认运动轴已停止（P0-3/R03）", 904, true),
                    cmdId)};
            }
            const auto r = m->stopAll(true);
            const auto after = m->snapshot();
            if (r.ok() && after.connection == ConnectionState::Connected &&
                after.quality == DataQuality::Fresh && after.allAxesStopped()) {
                return {SubsystemKind::Motion, "MOTION", CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !r.ok()
                ? r.error
                : ErrorInfo::make(
                      after.connection != ConnectionState::Connected ? ErrorCategory::Transport : ErrorCategory::Unknown,
                      "MOTION", "emergencyStopAll",
                      after.connection != ConnectionState::Connected
                          ? "发出停轴后 PLC 失联，无法确认运动轴已静止（P0-3/R03）"
                          : "急停未能确认运动轴新鲜静止反馈（P0-3/A4/R03）",
                      904, true);
            return {SubsystemKind::Motion, "MOTION", CommandResult::failed(failErr, cmdId)};
        }));
    }
    auto pushDetStop = [&](const char *name, IDetector *d) {
        if (!d) return;
        stopJobs.push_back(std::async(std::launch::async, [name, d, cmdId]() -> StopOutcome {
            const auto before = d->snapshot();
            if (before.connection == ConnectionState::Disconnected && !before.acquiring && !before.calibrating) {
                return {SubsystemKind::Detector, name, CommandResult::success(cmdId)};
            }
            CommandResult calRes = CommandResult::success(cmdId);
            if (before.calibrating) {
                calRes = d->cancelCalibration();
            }
            const auto stopRes = d->stop(cmdId);
            const auto after = d->snapshot();
            if (calRes.ok() && stopRes.ok() && !after.acquiring && !after.calibrating) {
                return {SubsystemKind::Detector, name, CommandResult::success(cmdId)};
            }
            const ErrorInfo failErr = !stopRes.ok()
                ? stopRes.error
                : (!calRes.ok()
                       ? calRes.error
                       : ErrorInfo::make(ErrorCategory::HardwareFault, name, "emergencyStopAll",
                                         "急停未能确认探测器已停止采集/校准（A4/R03）", 905, true));
            return {SubsystemKind::Detector, name, CommandResult::failed(failErr, cmdId)};
        }));
    };
    pushDetStop("D4343", impl_->suite.d4343);
    pushDetStop("DLINE", impl_->suite.dline);

    bool allStopped = true;
    ErrorInfo firstStopErr;
    std::string failedDevices;
    bool allSourcesOk = true;
    bool allMotionOk = true;
    bool allDetectorsOk = true;
    ErrorInfo sourceErr;
    ErrorInfo motionErr;
    ErrorInfo detectorErr;
    std::string sourceFailMsg;
    std::string detectorFailMsg;

    for (auto &job : stopJobs) {
        if (!job.valid()) continue;
        const auto outcome = job.get();
        if (!outcome.result.ok()) {
            allStopped = false;
            if (firstStopErr.ok()) firstStopErr = outcome.result.error;
            if (!failedDevices.empty()) failedDevices += ", ";
            failedDevices += outcome.device + "(" + outcome.result.error.message + ")";
            switch (outcome.kind) {
            case SubsystemKind::Source:
                allSourcesOk = false;
                if (sourceErr.ok()) sourceErr = outcome.result.error;
                if (!sourceFailMsg.empty()) sourceFailMsg += "; ";
                sourceFailMsg += outcome.device + ": " + outcome.result.error.message;
                break;
            case SubsystemKind::Motion:
                allMotionOk = false;
                if (motionErr.ok()) motionErr = outcome.result.error;
                break;
            case SubsystemKind::Detector:
                allDetectorsOk = false;
                if (detectorErr.ok()) detectorErr = outcome.result.error;
                if (!detectorFailMsg.empty()) detectorFailMsg += "; ";
                detectorFailMsg += outcome.device + ": " + outcome.result.error.message;
                break;
            }
        }
    }

    if (allSourcesOk) {
        finalSummary.beamOffResult = CommandResult::success(cmdId);
    } else {
        sourceErr.message = sourceFailMsg;
        finalSummary.beamOffResult = CommandResult::failed(sourceErr, cmdId);
    }
    if (allMotionOk) {
        finalSummary.motionStopResult = CommandResult::success(cmdId);
    } else {
        finalSummary.motionStopResult = CommandResult::failed(motionErr, cmdId);
    }
    if (allDetectorsOk) {
        finalSummary.detectorStopResult = CommandResult::success(cmdId);
    } else {
        detectorErr.message = detectorFailMsg;
        finalSummary.detectorStopResult = CommandResult::failed(detectorErr, cmdId);
    }

    if (!allStopped) {
        impl_->alarms.raiseAlarm(AlarmSeverity::Critical,
                                 firstStopErr.deviceId.empty() ? "SYSTEM" : firstStopErr.deviceId,
                                 {}, cmdId, firstStopErr.nativeCode,
                                 "急停收束部分失败（保持 FaultLocked）：" + failedDevices);
        impl_->alarms.recordAudit(currentRole(), "Safety", "SYSTEM", {}, cmdId,
                                  "emergencyStopAll", "FAILED: " + failedDevices, false);
        finalSummary.overall = CommandResult::failed(firstStopErr, cmdId);
        return finalSummary;
    }
    impl_->alarms.recordAudit(currentRole(), "Safety", "SYSTEM", {}, cmdId,
                              "emergencyStopAll", "All sources/detectors/axes confirmed stopped: " + reason,
                              true);
    finalSummary.overall = CommandResult::success(cmdId);
    return finalSummary;
}

bool DeviceManager::canManualMotionOperate() const {
    if (impl_->shutdownGateActive.load(std::memory_order_acquire)) {
        return false;
    }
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
    auto *motion = impl_->suite.motion;
    const auto before = motion->snapshot();
    if (before.szDzCoupled || before.szDzCouplingOwned) {
        if (!before.szDzCouplingOwned)
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::Busy,"MOTION",
                "initializeCtPosition","外部同步未解除，禁止初始化"),cmdId);
        const auto released = setManualSzDzCoupling(false);
        if (!released.ok()) return released;
        const auto after = motion->snapshot();
        if (after.quality != DataQuality::Fresh || after.szDzCoupled || after.szDzCouplingOwned ||
            !canManualMotionOperate())
            return CommandResult::rejected(ErrorInfo::make(ErrorCategory::NotReady,"MOTION",
                "initializeCtPosition","未确认 SZ/DZ 脱开，已取消初始化"),cmdId);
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
        {
            std::lock_guard<std::mutex> l(impl_->mutex);
            impl_->markMotionConnectedLocked();
            if(impl_->state==SystemState::Unconfigured) impl_->state=SystemState::Idle;
        }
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
    const auto before = impl_->suite.motion->snapshot();
    const bool confirmedStationary =
        before.connection == ConnectionState::Connected &&
        before.quality == DataQuality::Fresh &&
        before.allAxesStopped();
    auto r=impl_->suite.motion->disconnect();
    if (r.ok() && (confirmedStationary || before.connection == ConnectionState::Disconnected)) {
        std::lock_guard<std::mutex> lk(impl_->mutex);
        if (confirmedStationary || !impl_->motionEverConnected || impl_->motionCleanDisconnect) {
            impl_->markMotionCleanlyDisconnectedLocked();
        }
    }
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

CommandResult DeviceManager::setManualSzDzCoupling(bool enabled, std::uint64_t confirmExistingEpoch) {
    const auto id=nextCommandId();auto auth=impl_->requireEngineerAccess("MOTION","setManualSzDzCoupling",id);
    if(!auth.ok()) return auth;
    if(!impl_->suite.motion || !canManualMotionOperate()) return CommandResult::rejected(ErrorInfo::make(
        ErrorCategory::Busy,"MOTION","setManualSzDzCoupling","当前自动扫描占用运动轴或系统锁定，禁止同步切换"),id);
    CommandRequest req{id,"MOTION","manual",{}};
    const auto r=impl_->suite.motion->setManualSzDzCoupling(enabled,req,confirmExistingEpoch);
    const auto feedback=impl_->suite.motion->snapshot();
    std::string detail=confirmExistingEpoch?"confirm existing":(enabled?"enable":"disable");
    detail+=" epoch="+std::to_string(feedback.connectionEpoch)+" coupled="+std::to_string(feedback.szDzCoupled)
        +" owned="+std::to_string(feedback.szDzCouplingOwned)+" "+r.error.message;
    impl_->alarms.recordAudit(currentRole(),"Motion","MOTION",{},id,"setManualSzDzCoupling",detail,r.ok());
    return r;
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
    const auto cmdId = nextCommandId();
    if (!impl_->suite.motion) return CommandResult::success(cmdId);
    const auto before = impl_->suite.motion->snapshot();
    if (impl_->isMotionCleanlyOffline(before)) {
        return CommandResult::success(cmdId);
    }
    if (before.connection == ConnectionState::Disconnected) {
        const auto err = ErrorInfo::make(
            ErrorCategory::Transport, "MOTION", "stopAllMotion",
            "PLC 在运行期间失联，缺少新鲜静止反馈，无法确认运动轴已停止（P0-3/R03）", 904, true);
        impl_->enterFaultLocked(err);
        return CommandResult::failed(err, cmdId);
    }
    const auto r = impl_->suite.motion->stopAll(false);
    const auto after = impl_->suite.motion->snapshot();
    if (r.ok() && after.connection == ConnectionState::Connected &&
        after.quality == DataQuality::Fresh && after.allAxesStopped()) {
        return CommandResult::success(cmdId);
    }
    const ErrorInfo failErr = !r.ok()
        ? r.error
        : ErrorInfo::make(
              after.connection != ConnectionState::Connected ? ErrorCategory::Transport : ErrorCategory::Unknown,
              "MOTION", "stopAllMotion",
              after.connection != ConnectionState::Connected
                  ? "发出停轴后 PLC 失联，无法确认运动轴已静止（P0-3/R03）"
                  : "未能确认运动轴新鲜静止反馈（P0-3/R03）",
              904, true);
    impl_->enterFaultLocked(failErr);
    return CommandResult::failed(failErr, cmdId);
}

void DeviceManager::setShutdownGate(bool active) noexcept {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->shutdownGateActive.store(active, std::memory_order_release);
}

bool DeviceManager::isShutdownGateActive() const noexcept {
    return impl_->shutdownGateActive.load(std::memory_order_acquire);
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

    // T21 / P1-05: Always evaluate INACTIVE source anomalies BEFORE active-source
    // !allowXRay off-transition checks so inactive-source rogue emission or unconfirmed
    // OFF can NEVER be shadowed by an active source's transient off-state during Switching.
    const PairId curPair = activePair();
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
        if (!impl_->isSourceCleanlyOffline(inactiveId, inactSnap) &&
            !inactSnap.confirmedXRayOff()) {
            return ErrorInfo::make(
                ErrorCategory::Interlock, toString(inactiveId),
                "InactiveSourceUnconfirmedOff",
                "非活动射线源意外断开、状态未知或已过期，无法确认安全关束（A2/P1-05）",
                922, true);
        }
    }

    // T06: Verify active source & active detector connection and snapshot freshness!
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
        if (!allowXRay && sSnap.connection == ConnectionState::Faulted) {
            return ErrorInfo::make(
                ErrorCategory::HardwareFault, toString(pairSource(curPair)),
                "ActiveSourceFaulted",
                "当前活动射线源处于故障状态且关束状态未确认",
                922, true);
        }
        const bool srcCleanOffline = impl_->isSourceCleanlyOffline(pairSource(curPair), sSnap);
        if (requireSource || !srcCleanOffline) {
            if (sSnap.connection != ConnectionState::Connected) {
                if (!srcCleanOffline) {
                    return ErrorInfo::make(ErrorCategory::Interlock,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceUnexpectedDisconnect",
                                           "当前活动射线源意外断开，关束状态未确认（A2/R03）",
                                           923, true);
                }
            } else {
                if (sSnap.quality != DataQuality::Fresh || isTimestampStale(sSnap.updatedAt)) {
                    return ErrorInfo::make(ErrorCategory::StaleSnapshot,
                                           toString(pairSource(curPair)),
                                           "ActiveSourceHealth",
                                           "当前活动射线源状态快照已过期（Stale/Unknown）");
                }
                if (sSnap.isLockingXray) {
                    return ErrorInfo::make(ErrorCategory::HardwareFault,
                                           toString(pairSource(curPair)),
                                           "FlashoverLock",
                                           "当前活动射线源处于飞弧/高压锁定状态（IsLockingXray）");
                }
            }
        }
        // Active-source !allowXRay emission / unconfirmed-OFF checks run AFTER non-transient
        // interlock, inactive-source, fault, staleness, and flashover checks, and BEFORE
        // non-critical NotReady checks.
        if (!allowXRay) {
            if (sSnap.xrayActualOn.value_or(false)) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(curPair)),
                    "ActiveRogueEmissionGuard",
                    "检测到活动射线源在无出束授权状态下异常出束！立即执行紧急关束并锁定",
                    921, true);
            }
            if (sSnap.connection == ConnectionState::Connected && !sSnap.confirmedXRayOff()) {
                return ErrorInfo::make(
                    ErrorCategory::Interlock, toString(pairSource(curPair)),
                    "ActiveSourceUnconfirmedOff",
                    "活动射线源在非出束状态下关束反馈未知，无法确认安全关束",
                    922, true);
            }
        }
        if (requireSource && sSnap.connection != ConnectionState::Connected) {
            return ErrorInfo::make(ErrorCategory::NotReady,
                                   toString(pairSource(curPair)),
                                   "ActiveSourceHealth",
                                   "当前活动射线源未连接");
        }
    }
    if (requireDetector) {
        if (auto *actDet = impl_->det(pairDetector(curPair))) {
            const auto dSnap = actDet->snapshot();
            if (dSnap.connection != ConnectionState::Connected) {
                if (!dSnap.lastError.ok()) return dSnap.lastError;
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
    return ErrorInfo::none();
}

void DeviceManager::pollWatchdogSafetyGate() {
    SystemState beforeState{};
    std::uint64_t beforeSwitchEpoch = 0;
    std::optional<DeviceLease> lease;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        beforeState = impl_->state;
        beforeSwitchEpoch = impl_->switchEpoch;
        lease = impl_->currentLease;
    }
    if (beforeState == SystemState::Unconfigured) {
        return;
    }
    if (beforeState == SystemState::FaultLocked) {
        // Even when already FaultLocked, enforce immediate beam-off if any source is still emitting
        // (skip redundant calls while emergencyStopAll is already turning sources OFF).
        if (!impl_->emergencyStopInFlight.load(std::memory_order_acquire)) {
            for (auto *s : {impl_->suite.s600, impl_->suite.s300}) {
                if (s && s->snapshot().xrayActualOn.value_or(false)) {
                    (void)s->requestXRayOff(nextCommandId());
                }
            }
        }
        return;
    }

    const bool switchingBefore = (beforeState == SystemState::Switching);
    const bool requireSource = switchingBefore ? false : (!lease.has_value() || lease->allowXRay);
    const bool requireDetector = switchingBefore ? false : (!lease.has_value() || lease->allowDetector);
    const bool allowXRay = !switchingBefore && lease.has_value() && lease->allowXRay;
    const auto err = evaluateRuntimeSafetyGateScoped(
        std::chrono::milliseconds(5000), requireSource, requireDetector, allowXRay);
    if (err.ok()) {
        return;
    }

    SystemState afterState{};
    std::uint64_t afterSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        afterState = impl_->state;
        afterSwitchEpoch = impl_->switchEpoch;
    }

    // Watchdog-only transient handling: while requestSwitchPair has revoked the lease and is
    // actively turning the active source OFF (verifying confirmedXRayOff itself), ignore ONLY
    // the active source's expected off-transition. Real interlocks, stale feedback, faults,
    // and inactive-source anomalies are evaluated above and ALWAYS trip emergencyStopAll!
    const bool isSwitchingActiveOffTransient =
        (err.operation == "ActiveRogueEmissionGuard" ||
         err.operation == "ActiveSourceUnconfirmedOff") &&
        (beforeState == SystemState::Switching ||
         afterState == SystemState::Switching ||
         afterSwitchEpoch != beforeSwitchEpoch);
    if (isSwitchingActiveOffTransient) {
        return;
    }

    const bool activeState =
        (afterState == SystemState::Preparing || afterState == SystemState::Acquiring ||
         afterState == SystemState::Maintenance || afterState == SystemState::Stopping);
    const bool criticalHazard =
        (err.category == ErrorCategory::Interlock ||
         err.category == ErrorCategory::StaleSnapshot ||
         err.category == ErrorCategory::HardwareFault);
    bool realIdleDoorOnly = false;
    if (afterState == SystemState::Idle && !activeState && impl_->suite.safety) {
        const auto safeSnap = impl_->suite.safety->snapshot();
        realIdleDoorOnly = err.deviceId == "SAFETY" && err.operation == "DoorInterlock" &&
                           impl_->idleDoorOpen(safeSnap, afterState);
    }
    if (afterState != SystemState::FaultLocked && !realIdleDoorOnly &&
        (activeState || criticalHazard)) {
        (void)emergencyStopAll(err.message);
    }
}

ErrorInfo DeviceManager::checkRuntimeSafetyGate(
    std::chrono::milliseconds maxStaleAge) {
    std::optional<DeviceLease> lease;
    SystemState curSt{};
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        lease = impl_->currentLease;
        curSt = impl_->state;
    }
    const bool switching = (curSt == SystemState::Switching);
    const bool requireSource = switching ? false : (!lease.has_value() || lease->allowXRay);
    const bool requireDetector = switching ? false : (!lease.has_value() || lease->allowDetector);
    const bool allowXRay = !switching && lease.has_value() && lease->allowXRay;
    return checkRuntimeSafetyGateScoped(maxStaleAge, requireSource, requireDetector, allowXRay);
}

ErrorInfo DeviceManager::checkRuntimeSafetyGateScoped(
    std::chrono::milliseconds maxStaleAge,
    bool requireSource,
    bool requireDetector,
    bool allowXRay) {
    SystemState beforeState{};
    std::uint64_t beforeSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        beforeState = impl_->state;
        beforeSwitchEpoch = impl_->switchEpoch;
    }
    const bool switchingBefore = (beforeState == SystemState::Switching);
    const auto err = evaluateRuntimeSafetyGateScoped(
        maxStaleAge,
        switchingBefore ? false : requireSource,
        switchingBefore ? false : requireDetector,
        switchingBefore ? false : allowXRay);
    SystemState afterState{};
    std::uint64_t afterSwitchEpoch = 0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        afterState = impl_->state;
        afterSwitchEpoch = impl_->switchEpoch;
    }
    const bool inOrCrossedSwitch =
        beforeState == SystemState::Switching ||
        afterState == SystemState::Switching ||
        afterSwitchEpoch != beforeSwitchEpoch;
    if (!err.ok()) {
        // Shared business safety gate NEVER turns Switching into success!
        // While a pair switch is turning the old active source OFF, reject business callers
        // fail-closed with Busy without falsely latching FaultLocked; all real interlock,
        // staleness, fault, and inactive-source hazards still trip emergencyStopAll & return err.
        if (inOrCrossedSwitch &&
            (err.operation == "ActiveRogueEmissionGuard" ||
             err.operation == "ActiveSourceUnconfirmedOff")) {
            return ErrorInfo::make(
                ErrorCategory::Busy, "SwitchingCoordinator",
                "checkRuntimeSafetyGate",
                "系统正在切换组合，禁止执行或恢复采集/出束操作");
        }
        const bool activeState =
            (afterState == SystemState::Preparing || afterState == SystemState::Acquiring ||
             afterState == SystemState::Maintenance || afterState == SystemState::Stopping);
        const bool criticalHazard =
            (err.category == ErrorCategory::Interlock ||
             err.category == ErrorCategory::StaleSnapshot ||
             err.category == ErrorCategory::HardwareFault);
        bool realIdleDoorOnly = false;
        if (afterState == SystemState::Idle && !activeState && impl_->suite.safety) {
            const auto safeSnap = impl_->suite.safety->snapshot();
            realIdleDoorOnly = err.deviceId == "SAFETY" && err.operation == "DoorInterlock" &&
                               impl_->idleDoorOpen(safeSnap, afterState);
        }
        if (afterState != SystemState::FaultLocked && !realIdleDoorOnly &&
            (activeState || criticalHazard)) {
            (void)emergencyStopAll(err.message);
        }
        return err;
    }
    if (inOrCrossedSwitch) {
        return ErrorInfo::make(
            ErrorCategory::Busy, "SwitchingCoordinator",
            "checkRuntimeSafetyGate",
            "系统正在切换组合或组合已变更，禁止执行或恢复采集/出束操作");
    }
    return ErrorInfo::none();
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

void DeviceManager::forceSystemStateForCoordinator(SystemState state, std::uint64_t leaseId) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->state == SystemState::FaultLocked ||
        impl_->state == SystemState::Switching) {
        return;
    }
    if (leaseId != 0 &&
        (!impl_->currentLease.has_value() || impl_->currentLease->leaseId != leaseId)) {
        return;
    }
    impl_->state = state;
}

} // namespace ct::acq
