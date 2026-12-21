#include <xrayworx/Backend.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>
#include <thread>

namespace xrayworx {

struct SimulatedControl::Impl {
    mutable std::mutex mutex;
    bool flashoverPending = false;
    bool flashoverLock = false;
    bool xrayReadyDropped = false;
    bool unknownOffFeedback = false;
    bool readAccess = true;
    bool writeAccess = true;
    bool ackOnlyMode = false;
    bool staleOverride = false;
    bool rogueEmission = false;
    bool interlockOpen = false;
    bool vacuumFault = false;
    std::uint32_t interfaceErrorCode = 0;
    std::string interfaceErrorMsg;
    std::function<void()> setParametersHookForTest;
    std::atomic<std::uint64_t> backendXRayOnExecutions{0};
};

SimulatedControl::SimulatedControl() : impl_(std::make_shared<Impl>()) {}
SimulatedControl::~SimulatedControl() = default;

void SimulatedControl::injectFlashover(bool lockXray) {
    std::lock_guard lock(impl_->mutex);
    impl_->flashoverPending = true;
    impl_->flashoverLock = lockXray;
}

void SimulatedControl::clearFlashoverLock() {
    std::lock_guard lock(impl_->mutex);
    impl_->flashoverLock = false;
}

void SimulatedControl::injectXrayReadyDrop() {
    std::lock_guard lock(impl_->mutex);
    impl_->xrayReadyDropped = true;
}

void SimulatedControl::injectUnconfirmedXRayOff(bool unknownFeedback) {
    std::lock_guard lock(impl_->mutex);
    impl_->unknownOffFeedback = unknownFeedback;
}

void SimulatedControl::injectAccessRights(bool readAccess, bool writeAccess) {
    std::lock_guard lock(impl_->mutex);
    impl_->readAccess = readAccess;
    impl_->writeAccess = writeAccess;
}

void SimulatedControl::injectCommandAcknowledgeOnly(bool ackOnly) {
    std::lock_guard lock(impl_->mutex);
    impl_->ackOnlyMode = ackOnly;
}

void SimulatedControl::injectStaleState(bool stale) {
    std::lock_guard lock(impl_->mutex);
    impl_->staleOverride = stale;
}

void SimulatedControl::injectUnauthorizedEmission(bool rogueOn) {
    std::lock_guard lock(impl_->mutex);
    impl_->rogueEmission = rogueOn;
}

void SimulatedControl::injectInterlockOpen(bool open) {
    std::lock_guard lock(impl_->mutex);
    impl_->interlockOpen = open;
}

void SimulatedControl::injectVacuumFault(bool fault) {
    std::lock_guard lock(impl_->mutex);
    impl_->vacuumFault = fault;
}

void SimulatedControl::injectTubeInterfaceError(std::uint32_t errorCode,
                                                std::string message) {
    std::lock_guard lock(impl_->mutex);
    impl_->interfaceErrorCode = errorCode;
    impl_->interfaceErrorMsg = std::move(message);
}

void SimulatedControl::setSetParametersHookForTest(std::function<void()> hook) {
    std::lock_guard lock(impl_->mutex);
    impl_->setParametersHookForTest = std::move(hook);
}

std::uint64_t SimulatedControl::backendXRayOnExecutionCount() const noexcept {
    return impl_->backendXRayOnExecutions.load(std::memory_order_relaxed);
}

namespace {

using Clock = std::chrono::steady_clock;

Result fail(ErrorCode code, const char *op, std::string msg, int native = 0) {
    return Result::failure(code, op, std::move(msg), native);
}

class SimulatedBackend final : public Backend {
public:
    SimulatedBackend(SimulatedOptions opts, std::shared_ptr<SimulatedControl::Impl> ctrl)
        : opts_(std::move(opts)), ctrl_(std::move(ctrl)) {
        std::lock_guard lock(ctrl_->mutex);
        ctrl_->readAccess = opts_.initialReadAccess;
        ctrl_->writeAccess = opts_.initialWriteAccess;
    }

    void requestInterrupt() noexcept override {
        interruptRequested_.store(true, std::memory_order_release);
    }

    void clearInterrupt() noexcept override {
        interruptRequested_.store(false, std::memory_order_release);
    }

    Result connect(const ConnectionOptions &options,
                   DeviceInfo &info,
                   Telemetry &telemetry) override {
        if (opts_.failConnect) {
            return fail(ErrorCode::Disconnected, "connect",
                        "Simulated X-COM connection failure");
        }
        connected_ = true;
        connOpts_ = options;
        maintActive_ = false;

        info = {};
        info.serialNumber = opts_.serialNumber;
        info.ipAddress = options.plcIpAddress.empty() ? opts_.ipAddress : options.plcIpAddress;
        info.baseVersion = "X-SIM-1.7.4";
        info.plcVersion = "PLC-1.17.2";
        info.dateOfManufacture = "2024-01-15";
        info.dateOfInstallation = "2024-02-01";
        info.simulated = true;
        info.supportsStartUp = true;
        info.supportsRefresh = true;
        info.supportsSmartRefresh = true;
        info.supportsFilamentAdjust = true;
        info.supportsCenterActive = true;
        info.supportsCenterAll = true;
        info.configuredVacuum = true;
        info.configuredCooling1 = true;
        info.configuredCooling2 = true;
        info.limits.minKv = opts_.minKv;
        info.limits.maxKv = opts_.maxKv;
        info.limits.minCurrentMicroAmp = opts_.minCurrentMicroAmp;
        info.limits.maxCurrentMicroAmp = opts_.maxCurrentMicroAmp;
        info.limits.minPowerWatts = 0.5;
        info.limits.maxPowerWatts = opts_.maxPowerWatts;
        info.limits.maxValidKv = opts_.maxKv;
        info.limits.refreshLimitable = true;
        info.limits.startUpLimitedKvMin = opts_.minKv;
        info.limits.startUpLimitedKvMax = opts_.maxKv;
        info.limits.refreshLimitedKvMin = opts_.minKv;
        info.limits.refreshLimitedKvMax = opts_.maxKv;

        telemetry = {};
        telemetry.isInitialized = true;
        telemetry.tubeState = opts_.requireStartUpBeforeEmit
                                  ? TubeState::WaitingForStartUp
                                  : TubeState::Operational;
        telemetry.startupCompleted = !opts_.requireStartUpBeforeEmit;
        telemetry.demandKv = std::clamp(100.0, opts_.minKv, opts_.maxKv);
        telemetry.plcDemandKv = telemetry.demandKv;
        telemetry.demandCurrentMicroAmp =
            std::clamp(100.0, opts_.minCurrentMicroAmp, opts_.maxCurrentMicroAmp);
        telemetry.plcDemandCurrentMicroAmp = telemetry.demandCurrentMicroAmp;
        telemetry.demandPowerWatts =
            telemetry.demandKv * (telemetry.demandCurrentMicroAmp / 1000.0);
        telemetry.actualKv = 0.0;
        telemetry.actualCurrentMicroAmp = 0.0;
        telemetry.actualPowerWatts = 0.0;
        telemetry.xrayCommandedOn = false;
        telemetry.xrayActualOn = false;
        telemetry.xrayReady = false;
        telemetry.xrayReadyWithoutAutoFunc = false;
        telemetry.interlockOk = true;
        telemetry.vacuumOk = true;
        telemetry.vacuumValue = 1.2e-5;
        telemetry.cooling1Ok = true;
        telemetry.cooling2Ok = true;
        telemetry.lastCommandState = CommandState::Ok;
        applyControlOverrides(telemetry);
        if (telemetry.fresh) {
            telemetry.updatedAt = std::chrono::system_clock::now();
            telemetry.updatedAtMono = Clock::now();
        }
        return Result::success();
    }

    Result disconnect() override {
        connected_ = false;
        maintActive_ = false;
        return Result::success();
    }

    Result poll(DeviceInfo &, Telemetry &telemetry,
                MaintenanceProgress &maintenance) override {
        if (!connected_) {
            return fail(ErrorCode::Disconnected, "poll", "not connected");
        }
        std::uint32_t ifaceErr = 0;
        std::string ifaceMsg;
        bool ackOnly = false;
        {
            std::lock_guard lock(ctrl_->mutex);
            ifaceErr = ctrl_->interfaceErrorCode;
            ifaceMsg = ctrl_->interfaceErrorMsg;
            ackOnly = ctrl_->ackOnlyMode;
        }

        applyControlOverrides(telemetry);

        if (ifaceErr != 0) {
            return fail(ErrorCode::SdkError, "TubeInterfaceError",
                        ifaceMsg.empty() ? "Simulated TubeInterfaceError" : ifaceMsg,
                        static_cast<int>(ifaceErr));
        }

        if (maintActive_) {
            if (telemetry.isLockingXray || !telemetry.interlockOk || !telemetry.vacuumOk) {
                maintActive_ = false;
                maintenance.active = false;
                maintenance.commandState = CommandState::Error;
                maintenance.errorCode = 1001;
                maintenance.errorMessage =
                    "Maintenance interrupted by flashover, interlock or vacuum fault";
                telemetry.lastCommandState = CommandState::Error;
            } else if (ackOnly) {
                // Stay in Acknowledged so Source timeout detects stuck command (T08).
                maintenance.active = true;
                maintenance.commandState = CommandState::Acknowledged;
                maintenance.progressPercent = 25.0;
                telemetry.lastCommandState = CommandState::Acknowledged;
            } else {
                const auto elapsed =
                    std::chrono::duration_cast<std::chrono::milliseconds>(
                        Clock::now() - maintStartedAt_)
                        .count();
                const int settle = std::max(0, opts_.commandSettleMs);
                if (settle == 0 || elapsed >= settle) {
                    maintActive_ = false;
                    maintenance.active = false;
                    maintenance.commandState = CommandState::Ok;
                    maintenance.progressPercent = 100.0;
                    telemetry.lastCommandState = CommandState::Ok;
                    telemetry.tubeState = TubeState::Operational;
                    if (maintenance.kind == AutoFunction::StartUp ||
                        maintenance.kind == AutoFunction::Refresh ||
                        maintenance.kind == AutoFunction::SmartRefresh) {
                        telemetry.startupCompleted = true;
                    }
                } else {
                    maintenance.active = true;
                    maintenance.commandState = CommandState::Busy;
                    maintenance.progressPercent =
                        std::clamp(25.0 + 70.0 * (double(elapsed) / double(settle)), 25.0, 95.0);
                    telemetry.lastCommandState = CommandState::Busy;
                    telemetry.tubeState = TubeState::ProcessingAutoFunc;
                }
            }
        }

        if (telemetry.fresh) {
            telemetry.updatedAt = std::chrono::system_clock::now();
            telemetry.updatedAtMono = Clock::now();
        }
        return Result::success();
    }

    Result setParameters(const DemandParameters &params, Telemetry &telemetry) override {
        std::function<void()> hook;
        {
            std::lock_guard lock(ctrl_->mutex);
            hook = ctrl_->setParametersHookForTest;
        }
        if (hook) {
            hook();
        }
        if (!connected_) {
            return fail(ErrorCode::Disconnected, "setParameters", "not connected");
        }
        applyControlOverrides(telemetry);
        if (!telemetry.fresh) {
            return fail(ErrorCode::StaleState, "setParameters",
                        "X-COM telemetry snapshot is stale");
        }
        if (!telemetry.hasReadWriteAccess) {
            return fail(ErrorCode::PermissionDenied, "setParameters",
                        "X-COM HasReadWriteAccess is false");
        }
        const double watts = params.kv * (params.currentMicroAmp / 1000.0);
        if (params.kv < opts_.minKv || params.kv > opts_.maxKv ||
            params.currentMicroAmp < opts_.minCurrentMicroAmp ||
            params.currentMicroAmp > opts_.maxCurrentMicroAmp ||
            watts > opts_.maxPowerWatts + 1e-6) {
            return fail(ErrorCode::InvalidArgument, "setParameters",
                        "Demand kV, current or target power exceeds allowed tube envelope");
        }
        if (params.targetPowerWatts.has_value() &&
            *params.targetPowerWatts > opts_.maxPowerWatts + 1e-6) {
            return fail(ErrorCode::InvalidArgument, "setParameters",
                        "Requested target power exceeds allowed tube maximum");
        }

        telemetry.activeControlMode = params.controlMode;
        telemetry.demandKv = params.kv;
        telemetry.plcDemandKv = params.kv;
        telemetry.demandCurrentMicroAmp = params.currentMicroAmp;
        telemetry.plcDemandCurrentMicroAmp = params.currentMicroAmp;
        telemetry.demandPowerWatts = params.targetPowerWatts.value_or(watts);
        if (telemetry.xrayActualOn.value_or(false)) {
            telemetry.actualKv = params.kv;
            telemetry.actualCurrentMicroAmp = params.currentMicroAmp;
            telemetry.actualPowerWatts = telemetry.demandPowerWatts;
            telemetry.hvStable = true;
            telemetry.currentStable = true;
        }
        telemetry.lastCommandState = CommandState::Ok;
        telemetry.updatedAt = std::chrono::system_clock::now();
        telemetry.updatedAtMono = Clock::now();
        return Result::success();
    }

    Result startMaintenance(const MaintenanceOptions &options,
                            MaintenanceProgress &maintenance,
                            Telemetry &telemetry) override {
        if (!connected_) {
            return fail(ErrorCode::Disconnected, "startMaintenance", "not connected");
        }
        applyControlOverrides(telemetry);
        if (!telemetry.hasReadWriteAccess) {
            return fail(ErrorCode::PermissionDenied, "startMaintenance",
                        "Missing X-COM HasReadWriteAccess for auto-function");
        }
        if (telemetry.isLockingXray) {
            return fail(ErrorCode::FlashoverLocked, "startMaintenance",
                        "Flashover IsLockingXray is active");
        }
        if (!telemetry.interlockOk || !telemetry.vacuumOk) {
            return fail(ErrorCode::Interlock, "startMaintenance",
                        "Interlock open or vacuum insufficient");
        }
        if (options.kind == AutoFunction::SmartRefresh &&
            telemetry.demandKv + 10.0 > opts_.maxKv + 1e-6) {
            return fail(ErrorCode::InvalidArgument, "SmartRefresh",
                        "SmartRefresh requires warming up to demand +10 kV which exceeds maxKv");
        }
        if (options.limitedKv.has_value() &&
            (*options.limitedKv < opts_.minKv || *options.limitedKv > opts_.maxKv)) {
            return fail(ErrorCode::InvalidArgument, "startMaintenance",
                        "LimitedKV outside tube voltage envelope");
        }

        bool ackOnly = false;
        {
            std::lock_guard lock(ctrl_->mutex);
            ackOnly = ctrl_->ackOnlyMode;
        }

        maintActive_ = true;
        maintStartedAt_ = Clock::now();
        maintenance.kind = options.kind;
        maintenance.active = true;
        maintenance.commandState = CommandState::Acknowledged;
        maintenance.progressPercent = 25.0;
        maintenance.errorCode = 0;
        maintenance.errorMessage.clear();
        telemetry.lastCommandState = CommandState::Acknowledged;
        telemetry.tubeState = TubeState::ProcessingAutoFunc;

        if (ackOnly) {
            // Leave active at Acknowledged so timeout triggers on deadline.
            return Result::success();
        }
        if (opts_.commandSettleMs <= 0) {
            maintActive_ = false;
            maintenance.active = false;
            maintenance.commandState = CommandState::Ok;
            maintenance.progressPercent = 100.0;
            telemetry.lastCommandState = CommandState::Ok;
            telemetry.tubeState = TubeState::Operational;
            if (options.kind == AutoFunction::StartUp ||
                options.kind == AutoFunction::Refresh ||
                options.kind == AutoFunction::SmartRefresh) {
                telemetry.startupCompleted = true;
            }
        }
        return Result::success();
    }

    Result cancelMaintenance(MaintenanceProgress &maintenance,
                             Telemetry &telemetry) override {
        maintActive_ = false;
        maintenance.active = false;
        maintenance.commandState = CommandState::Warning;
        telemetry.xrayCommandedOn = false;
        telemetry.xrayReady = false;
        telemetry.actualKv = 0.0;
        telemetry.actualCurrentMicroAmp = 0.0;
        telemetry.actualPowerWatts = 0.0;
        if (telemetry.hasReadAccess) {
            telemetry.xrayActualOn = false;
        }
        return Result::success();
    }

    Result requestXRayOn(Telemetry &telemetry) override {
        ctrl_->backendXRayOnExecutions.fetch_add(1, std::memory_order_relaxed);
        if (!connected_) {
            return fail(ErrorCode::Disconnected, "requestXRayOn", "not connected");
        }
        applyControlOverrides(telemetry);
        if (!telemetry.fresh) {
            return fail(ErrorCode::StaleState, "requestXRayOn",
                        "X-COM telemetry is stale; X-ray ON blocked");
        }
        if (!telemetry.hasReadWriteAccess) {
            return fail(ErrorCode::PermissionDenied, "requestXRayOn",
                        "X-COM HasReadWriteAccess is false; X-ray ON blocked");
        }
        if (telemetry.isLockingXray) {
            return fail(ErrorCode::FlashoverLocked, "requestXRayOn",
                        "Flashover IsLockingXray is active; X-ray ON blocked");
        }
        if (!telemetry.interlockOk || !telemetry.vacuumOk) {
            return fail(ErrorCode::Interlock, "requestXRayOn",
                        "Tube interlock or vacuum not OK; X-ray ON blocked");
        }
        if (opts_.requireStartUpBeforeEmit && !telemetry.startupCompleted) {
            return fail(ErrorCode::InvalidState, "requestXRayOn",
                        "StartUp must complete before enabling X-ray");
        }

        bool ackOnly = false;
        {
            std::lock_guard lock(ctrl_->mutex);
            ackOnly = ctrl_->ackOnlyMode;
            ctrl_->xrayReadyDropped = false;
        }

        telemetry.lastCommandState = CommandState::Acknowledged;
        if (ackOnly) {
            return fail(ErrorCode::Timeout, "requestXRayOn",
                        "XRayOn stayed in Acknowledged state; XrayReady timeout");
        }

        telemetry.xrayCommandedOn = true;
        if (opts_.commandSettleMs > 0) {
            const auto deadline =
                Clock::now() + std::chrono::milliseconds(opts_.commandSettleMs);
            while (Clock::now() < deadline) {
                if (interruptRequested_.load(std::memory_order_acquire)) {
                    telemetry.xrayCommandedOn = false;
                    return fail(ErrorCode::Canceled, "requestXRayOn",
                                "XRayOn interrupted by urgent XRayOff/cancel");
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
        }
        applyControlOverrides(telemetry);
        if (telemetry.isLockingXray) {
            return fail(ErrorCode::FlashoverLocked, "requestXRayOn",
                        "Flashover occurred while ramping high voltage");
        }

        telemetry.xrayActualOn = true;
        telemetry.actualKv = telemetry.demandKv;
        telemetry.actualCurrentMicroAmp = telemetry.demandCurrentMicroAmp;
        telemetry.actualPowerWatts =
            telemetry.actualKv * (telemetry.actualCurrentMicroAmp / 1000.0);
        telemetry.hvStable = true;
        telemetry.currentStable = true;
        telemetry.xrayReady = true;
        telemetry.xrayReadyWithoutAutoFunc = true;
        telemetry.lastCommandState = CommandState::Ok;
        telemetry.tubeState = TubeState::Operational;
        telemetry.updatedAt = std::chrono::system_clock::now();
        telemetry.updatedAtMono = Clock::now();
        return Result::success();
    }

    Result requestXRayOff(Telemetry &telemetry) override {
        telemetry.xrayCommandedOn = false;
        telemetry.xrayReady = false;
        telemetry.xrayReadyWithoutAutoFunc = false;
        telemetry.actualKv = 0.0;
        telemetry.actualCurrentMicroAmp = 0.0;
        telemetry.actualPowerWatts = 0.0;
        telemetry.hvStable = false;
        telemetry.currentStable = false;
        telemetry.updatedAt = std::chrono::system_clock::now();

        bool unknownOff = false;
        bool readAccess = true;
        {
            std::lock_guard lock(ctrl_->mutex);
            unknownOff = ctrl_->unknownOffFeedback;
            readAccess = ctrl_->readAccess;
            ctrl_->rogueEmission = false;
        }
        telemetry.hasReadAccess = readAccess;
        if (unknownOff || !readAccess) {
            telemetry.xrayActualOn = std::nullopt;
            telemetry.fresh = false;
            return fail(ErrorCode::SdkError, "requestXRayOff",
                        "XRayOff sent, but MonitorValue feedback is unavailable");
        }
        telemetry.xrayActualOn = false;
        telemetry.lastCommandState = CommandState::Ok;
        telemetry.updatedAtMono = Clock::now();
        return Result::success();
    }

    Result resetFault(Telemetry &telemetry) override {
        if (!connected_) {
            return fail(ErrorCode::Disconnected, "resetFault", "not connected");
        }
        applyControlOverrides(telemetry);
        bool unknownOff = false;
        {
            std::lock_guard lock(ctrl_->mutex);
            unknownOff = ctrl_->unknownOffFeedback;
        }
        if (telemetry.isLockingXray) {
            return fail(ErrorCode::FlashoverLocked, "resetFault",
                        "PLC flashover recovery still locking X-ray");
        }
        if (unknownOff || !telemetry.hasReadAccess) {
            return fail(ErrorCode::InvalidState, "resetFault",
                        "Actual X-ray OFF feedback still unavailable");
        }
        if (!telemetry.interlockOk || !telemetry.vacuumOk) {
            return fail(ErrorCode::Interlock, "resetFault",
                        "Interlock or vacuum fault still active");
        }
        {
            std::lock_guard lock(ctrl_->mutex);
            ctrl_->staleOverride = false;
            ctrl_->xrayReadyDropped = false;
            ctrl_->interfaceErrorCode = 0;
            ctrl_->interfaceErrorMsg.clear();
        }
        telemetry.fresh = true;
        if (!telemetry.xrayActualOn.has_value()) {
            telemetry.xrayActualOn = false;
        }
        telemetry.lastCommandState = CommandState::Ok;
        telemetry.updatedAt = std::chrono::system_clock::now();
        telemetry.updatedAtMono = Clock::now();
        return Result::success();
    }

private:
    void applyControlOverrides(Telemetry &t) {
        std::lock_guard lock(ctrl_->mutex);
        t.hasReadAccess = ctrl_->readAccess;
        t.hasReadWriteAccess = ctrl_->readAccess && ctrl_->writeAccess;
        const AccessState acc = !ctrl_->readAccess
                                    ? AccessState::Denied
                                    : (ctrl_->writeAccess ? AccessState::ReadWrite
                                                          : AccessState::ReadOnly);
        t.hvAccess = acc;
        t.currentAccess = acc;
        t.xrayOnAccess = acc;
        t.xrayOffAccess = acc;

        t.fresh = !ctrl_->staleOverride && ctrl_->readAccess;
        t.interlockOk = !ctrl_->interlockOpen;
        t.vacuumOk = !ctrl_->vacuumFault;
        t.isLockingXray = ctrl_->flashoverLock;

        if (ctrl_->flashoverPending) {
            ctrl_->flashoverPending = false;
            ++t.flashoverCount;
            t.xrayReady = false;
            t.xrayReadyWithoutAutoFunc = false;
            t.xrayCommandedOn = false;
            t.xrayActualOn = false;
            t.actualKv = 0.0;
            t.actualCurrentMicroAmp = 0.0;
            t.actualPowerWatts = 0.0;
            t.lastCommandState = CommandState::Error;
        }
        if (ctrl_->xrayReadyDropped) {
            t.xrayReady = false;
        }
        if (ctrl_->rogueEmission) {
            t.xrayActualOn = true;
        }
        if (!ctrl_->readAccess) {
            t.xrayActualOn = std::nullopt;
        }
    }

    SimulatedOptions opts_;
    std::shared_ptr<SimulatedControl::Impl> ctrl_;
    ConnectionOptions connOpts_;
    bool connected_ = false;
    bool maintActive_ = false;
    Clock::time_point maintStartedAt_{};
    std::atomic<bool> interruptRequested_{false};
};

} // namespace

std::unique_ptr<Backend> makeSimulatedBackend(
    SimulatedOptions options,
    std::shared_ptr<SimulatedControl> *outControl) {
    auto ctrl = std::make_shared<SimulatedControl>();
    auto impl = ctrl->impl();
    if (outControl) {
        *outControl = std::move(ctrl);
    }
    return std::make_unique<SimulatedBackend>(std::move(options), std::move(impl));
}

} // namespace xrayworx
