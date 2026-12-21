#pragma once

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

inline CommandResult manualBudget(CommandRequest &request,double distance,double speed) {
    if(!std::isfinite(distance) || !std::isfinite(speed) || speed<0.01)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","manualBudget","距离或速度无效"),request.commandId);
    const long double milliseconds=(std::abs(static_cast<long double>(distance))/speed+10.0L)*1000.0L;
    const auto available=std::chrono::duration_cast<std::chrono::milliseconds>(SteadyClock::time_point::max()-SteadyClock::now()).count();
    if(milliseconds>static_cast<long double>(available)/2)
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::InvalidArgument,"MOTION","manualBudget","运动时长超出可表示范围"),request.commandId);
    request.timeout=std::chrono::milliseconds(static_cast<std::int64_t>(std::ceil(milliseconds)));
    return CommandResult::success(request.commandId);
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
    std::shared_ptr<const std::function<void(const ErrorInfo &)>> emergencyHook;
    std::function<void(const std::string &)> abortActiveRunHook;
    std::shared_ptr<const std::function<void()>> emergencyStopAfterLatchHookForTest;
    std::shared_ptr<const std::function<void()>> resetBeforeWaitHookForTest;
    std::shared_ptr<const std::function<void()>> resetBeforeCommitHookForTest;
    std::atomic<int> switchDelayForTestMs{0};
    std::map<std::string, std::shared_ptr<IDetector>> pluginDetectors;

    // Independent safety watchdog thread (not dependent on UI timers!)
    std::atomic<bool> emergencyStopInFlight{false};
    std::uint64_t faultEpoch = 0;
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

    // Latch FaultLocked state & bump faultEpoch while caller already holds `mutex`.
    void latchFaultStateAlreadyLocked() {
        state = SystemState::FaultLocked;
        ++faultEpoch;
        currentLease.reset();
        manualXRayLeaseId = 0;
        manualXRayCoAttached = false;
        directCoLeaseId = 0;
        calibrationLeaseId = 0;
        pendingPair.reset();
    }

    // Locks mutex ONLY for state transition; invokes AlarmAuditService strictly
    // outside impl_->mutex to prevent any lock-order inversion (#7)!
    void enterFaultLocked(const ErrorInfo &err) {
        {
            std::lock_guard<std::mutex> lock(mutex);
            latchFaultStateAlreadyLocked();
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

} // namespace ct::acq
