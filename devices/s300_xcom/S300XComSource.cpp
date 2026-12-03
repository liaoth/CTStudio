#include "S300XComSource.h"

#include <xrayworx/Source.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <mutex>

namespace ct::acq {
namespace {

ErrorInfo mapXRayWorXError(const xrayworx::Result &res) {
    if (res) return ErrorInfo::none();
    ErrorCategory cat = ErrorCategory::Unknown;
    bool field = false;
    switch (res.code) {
    case xrayworx::ErrorCode::InvalidArgument:
        cat = ErrorCategory::InvalidArgument;
        break;
    case xrayworx::ErrorCode::InvalidState:
    case xrayworx::ErrorCode::Disconnected:
        cat = ErrorCategory::NotReady;
        break;
    case xrayworx::ErrorCode::Unsupported:
    case xrayworx::ErrorCode::SdkUnavailable:
        cat = ErrorCategory::CapabilityUnsupported;
        field = true;
        break;
    case xrayworx::ErrorCode::PermissionDenied:
        cat = ErrorCategory::PermissionDenied;
        break;
    case xrayworx::ErrorCode::Busy:
        cat = ErrorCategory::Busy;
        break;
    case xrayworx::ErrorCode::Timeout:
        cat = ErrorCategory::Timeout;
        break;
    case xrayworx::ErrorCode::Canceled:
        cat = ErrorCategory::Canceled;
        break;
    case xrayworx::ErrorCode::Interlock:
        cat = ErrorCategory::Interlock;
        field = true;
        break;
    case xrayworx::ErrorCode::FlashoverLocked:
    case xrayworx::ErrorCode::SdkError:
    case xrayworx::ErrorCode::InternalError:
        cat = ErrorCategory::HardwareFault;
        field = true;
        break;
    case xrayworx::ErrorCode::StaleState:
        cat = ErrorCategory::StaleSnapshot;
        break;
    case xrayworx::ErrorCode::None:
        return ErrorInfo::none();
    }
    return ErrorInfo::make(cat, "S300", res.operation, res.message, res.nativeCode, field);
}

SourceCommandState mapCommandState(xrayworx::CommandState st) {
    switch (st) {
    case xrayworx::CommandState::Ok: return SourceCommandState::OK;
    case xrayworx::CommandState::Acknowledged: return SourceCommandState::Acknowledged;
    case xrayworx::CommandState::Busy: return SourceCommandState::Busy;
    case xrayworx::CommandState::Warning: return SourceCommandState::Warning;
    case xrayworx::CommandState::Error: return SourceCommandState::Error;
    }
    return SourceCommandState::Error;
}

xrayworx::AutoFunction mapMaintenanceKind(SourceMaintenanceKind kind) {
    switch (kind) {
    case SourceMaintenanceKind::StartUp: return xrayworx::AutoFunction::StartUp;
    case SourceMaintenanceKind::SmartRefresh: return xrayworx::AutoFunction::SmartRefresh;
    case SourceMaintenanceKind::FilamentAdjust: return xrayworx::AutoFunction::FilamentAdjust;
    case SourceMaintenanceKind::CenterActive: return xrayworx::AutoFunction::CenterActive;
    }
    return xrayworx::AutoFunction::StartUp;
}

} // namespace

struct S300XComSource::Impl {
    S300XComOptions opts;
    std::shared_ptr<xrayworx::SimulatedControl> simControl;
    std::unique_ptr<xrayworx::Source> source;
    std::atomic<bool> ackOnlyInjected{false};

    explicit Impl(S300XComOptions options) : opts(std::move(options)) {
        if (opts.useRealCom) {
            source = std::make_unique<xrayworx::Source>(xrayworx::makeComBackend());
        } else {
            xrayworx::SimulatedOptions sim{};
            sim.serialNumber = opts.expectedSerial;
            sim.ipAddress = opts.plcIpAddress.empty() ? "127.0.0.1" : opts.plcIpAddress;
            sim.minKv = 20.0;
            sim.maxKv = opts.maxAllowedKv;
            sim.minCurrentMicroAmp = 5.0;
            sim.maxCurrentMicroAmp = opts.maxAllowedMicroAmp;
            sim.maxPowerWatts = opts.maxPowerWatts;
            sim.commandSettleMs = opts.commandSettleMs;
            source = std::make_unique<xrayworx::Source>(
                xrayworx::makeSimulatedBackend(sim, &simControl));
        }
    }

    ~Impl() {
        if (source) {
            (void)source->requestXRayOff().get();
            (void)source->disconnect().get();
        }
    }

    void syncIfConnected() {
        if (source && source->snapshot().state != xrayworx::State::Disconnected) {
            (void)source->query().get();
        }
    }
};

S300XComSource::S300XComSource(S300XComOptions options)
    : impl_(std::make_unique<Impl>(std::move(options))) {}

S300XComSource::~S300XComSource() = default;

SourceSnapshot S300XComSource::snapshot() const {
    const auto raw = impl_->source->snapshot();
    SourceSnapshot snap;
    snap.identity.logicalId = "S300";
    snap.identity.vendor = "X-RAY WorX";
    snap.identity.model = "XWT-300-CT (X-COM)";
    // Never fabricate a serial number from expectedSerial when real COM reports empty.
    snap.identity.serialNumber =
        impl_->opts.useRealCom ? raw.device.serialNumber : impl_->opts.expectedSerial;
    if (!raw.device.baseVersion.empty() || !raw.device.plcVersion.empty()) {
        snap.identity.sdkOrFirmwareVersion =
            raw.device.baseVersion + " / " + raw.device.plcVersion;
    } else {
        snap.identity.sdkOrFirmwareVersion =
            impl_->opts.useRealCom ? "X-COM-Unconnected" : "X-SIM-1.7.4 / PLC-1.17.2";
    }
    snap.identity.simulated = !impl_->opts.useRealCom;
    snap.identity.hardwareConfirmed =
        !impl_->opts.useRealCom || (raw.telemetry.isInitialized && !raw.device.serialNumber.empty());

    switch (raw.state) {
    case xrayworx::State::Disconnected:
        snap.connection = ConnectionState::Disconnected;
        snap.quality = DataQuality::Unknown;
        break;
    case xrayworx::State::Connecting:
        snap.connection = ConnectionState::Connecting;
        snap.quality = DataQuality::Unknown;
        break;
    case xrayworx::State::Ready:
    case xrayworx::State::Maintenance:
    case xrayworx::State::Emitting:
        snap.connection = ConnectionState::Connected;
        snap.quality = raw.telemetry.fresh ? DataQuality::Fresh
                                           : (raw.telemetry.hasReadAccess ? DataQuality::Stale
                                                                          : DataQuality::Unknown);
        break;
    case xrayworx::State::Faulted:
        snap.connection = raw.telemetry.isInitialized ? ConnectionState::Connected
                                                      : ConnectionState::Faulted;
        snap.quality = raw.telemetry.fresh ? DataQuality::Fresh
                                           : (raw.telemetry.hasReadAccess ? DataQuality::Stale
                                                                          : DataQuality::Unknown);
        break;
    }

    // Preserve real backend telemetry timestamp instead of overwriting with SteadyClock::now().
    snap.updatedAt = raw.telemetry.updatedAtMono;
    snap.capabilities.known =
        !impl_->opts.useRealCom || (snap.connection == ConnectionState::Connected);
    snap.capabilities.supportsFocusSelection = false;
    snap.capabilities.supportsStartup =
        !impl_->opts.useRealCom ? true : raw.device.supportsStartUp;
    snap.capabilities.supportsSmartRefresh =
        !impl_->opts.useRealCom ? true : raw.device.supportsSmartRefresh;
    snap.capabilities.supportsFilamentAdjust =
        !impl_->opts.useRealCom ? true : raw.device.supportsFilamentAdjust;
    snap.capabilities.supportsCenterActive =
        !impl_->opts.useRealCom ? true : raw.device.supportsCenterActive;
    snap.capabilities.supportsKeepOnBetweenProjections = true;
    const double minKv = raw.device.limits.minKv > 0.0 ? raw.device.limits.minKv : 20.0;
    const double maxKv =
        raw.device.limits.maxKv > 0.0 ? raw.device.limits.maxKv : impl_->opts.maxAllowedKv;
    const double minUa =
        raw.device.limits.minCurrentMicroAmp > 0.0 ? raw.device.limits.minCurrentMicroAmp : 5.0;
    const double maxUa = raw.device.limits.maxCurrentMicroAmp > 0.0
                             ? raw.device.limits.maxCurrentMicroAmp
                             : impl_->opts.maxAllowedMicroAmp;
    const double maxW = raw.device.limits.maxPowerWatts > 0.0 ? raw.device.limits.maxPowerWatts
                                                              : impl_->opts.maxPowerWatts;
    snap.capabilities.focusLimits.push_back(
        {FocalSpot::Small, minKv, maxKv, minUa, maxUa, maxW});

    snap.hasReadAccess = raw.telemetry.hasReadAccess;
    snap.hasReadWriteAccess = raw.telemetry.hasReadWriteAccess;
    snap.demandKv = raw.telemetry.demandKv;
    snap.actualKv = raw.telemetry.actualKv;
    snap.demandMicroAmp = raw.telemetry.demandCurrentMicroAmp;
    snap.actualMicroAmp = raw.telemetry.actualCurrentMicroAmp;
    snap.xrayCommandedOn = raw.telemetry.xrayCommandedOn;
    snap.xrayActualOn = raw.telemetry.xrayActualOn;
    snap.xrayReady = raw.telemetry.xrayReady;
    snap.startupCompleted = raw.telemetry.startupCompleted;
    snap.vacuumOk = raw.telemetry.vacuumOk;
    snap.sourceInterlockOk = raw.telemetry.interlockOk;
    snap.isLockingXray = raw.telemetry.isLockingXray;
    snap.flashoverCount = raw.telemetry.flashoverCount;
    snap.commandState = mapCommandState(raw.telemetry.lastCommandState);
    snap.progressPercent = static_cast<int>(std::lround(raw.maintenance.progressPercent));
    snap.lastError = mapXRayWorXError(raw.lastError);
    return snap;
}

CommandResult S300XComSource::connect() {
    xrayworx::ConnectionOptions conn;
    conn.comProgId = impl_->opts.comProgId;
    conn.plcIpAddress = impl_->opts.plcIpAddress;
    conn.defaultDataPath = impl_->opts.defaultDataPath;
    conn.appDataPath = impl_->opts.appDataPath;
    conn.userDataPath = impl_->opts.userDataPath;
    conn.keepDefaultLogging = impl_->opts.keepDefaultLogging;
    conn.inprocServerDll = impl_->opts.inprocServerDll;
    conn.connectTimeout = std::chrono::milliseconds(std::max(100, impl_->opts.connectTimeoutMs));
    conn.commandTimeout = std::chrono::milliseconds(std::max(100, impl_->opts.commandTimeoutMs));
    conn.maintenanceTimeout =
        std::chrono::milliseconds(std::max(100, impl_->opts.maintenanceTimeoutMs));

    const auto res = impl_->source->connect(std::move(conn)).get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res));
    }
    return CommandResult::success();
}

CommandResult S300XComSource::disconnect() {
    const auto res = impl_->source->disconnect().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res));
    }
    return CommandResult::success();
}

CommandResult S300XComSource::configure(double kv, double microAmp,
                                       const CommandRequest &req) {
    xrayworx::DemandParameters params;
    params.kv = kv;
    params.currentMicroAmp = microAmp;
    params.controlMode = xrayworx::OutControlMode::TargetCurrent;
    const auto res = impl_->source->setParameters(params).get();
    if (!res) {
        return CommandResult::rejected(mapXRayWorXError(res), req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::selectFocus(FocalSpot spot, const CommandRequest &req) {
    if (spot != FocalSpot::Small) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "S300", "selectFocus",
                            "S300 微焦点源不支持 S600 大小焦点档位切换"),
            req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::prepare(const CommandRequest &req) {
    return runMaintenance(SourceMaintenanceKind::StartUp, req);
}

CommandResult S300XComSource::runMaintenance(SourceMaintenanceKind kind,
                                            const CommandRequest &req) {
    if (!req.lease.valid() || !req.lease.allowXRay ||
        pairSource(req.lease.pair) != SourceId::S300) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::Interlock, "S300", "runMaintenance",
                            "X-COM 准备/维护操作可能产生射线，必须持有活动源授权（REQ-04/T09）"),
            req.commandId);
    }

    xrayworx::MaintenanceOptions mo;
    mo.kind = mapMaintenanceKind(kind);
    mo.timeout = impl_->ackOnlyInjected.load()
                     ? std::chrono::milliseconds(40)
                     : std::chrono::milliseconds(std::max(100, impl_->opts.maintenanceTimeoutMs));

    const auto res = impl_->source->runMaintenance(mo).get();
    if (!res) {
        const auto err = mapXRayWorXError(res);
        if (err.category == ErrorCategory::Timeout || err.category == ErrorCategory::HardwareFault) {
            return CommandResult::failed(err, req.commandId);
        }
        return CommandResult::rejected(err, req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::requestXRayOn(const CommandRequest &req) {
    if (!req.lease.valid() || !req.lease.allowXRay ||
        pairSource(req.lease.pair) != SourceId::S300) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::LeaseConflict, "S300", "requestXRayOn",
                            "拒绝非授权 S300 出束请求"),
            req.commandId);
    }
    const auto res = impl_->source->requestXRayOn().get();
    if (!res) {
        const auto err = mapXRayWorXError(res);
        if (err.category == ErrorCategory::Timeout || err.category == ErrorCategory::HardwareFault) {
            return CommandResult::failed(err, req.commandId);
        }
        return CommandResult::rejected(err, req.commandId);
    }
    return CommandResult::success(req.commandId);
}

CommandResult S300XComSource::requestXRayOff(std::uint64_t commandId) {
    const auto res = impl_->source->requestXRayOff().get();
    if (!res) {
        auto err = mapXRayWorXError(res);
        err.category = ErrorCategory::Unknown;
        return CommandResult::failed(err, commandId);
    }
    return CommandResult::success(commandId);
}

CommandResult S300XComSource::resetFault(const CommandRequest &req) {
    const auto res = impl_->source->resetFault().get();
    if (!res) {
        return CommandResult::failed(mapXRayWorXError(res), req.commandId);
    }
    return CommandResult::success(req.commandId);
}

void S300XComSource::injectFlashover(bool lockXray) {
    if (impl_->simControl) {
        impl_->simControl->injectFlashover(lockXray);
        impl_->syncIfConnected();
    }
}

void S300XComSource::clearFlashoverLock() {
    if (impl_->simControl) {
        impl_->simControl->clearFlashoverLock();
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectXrayReadyDrop() {
    if (impl_->simControl) {
        impl_->simControl->injectXrayReadyDrop();
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectUnconfirmedXRayOff(bool unknownFeedback) {
    if (impl_->simControl) {
        impl_->simControl->injectUnconfirmedXRayOff(unknownFeedback);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectAccessRights(bool readAccess, bool writeAccess) {
    if (impl_->simControl) {
        impl_->simControl->injectAccessRights(readAccess, writeAccess);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectCommandAcknowledgeOnly(bool ackOnly) {
    impl_->ackOnlyInjected.store(ackOnly);
    if (impl_->simControl) {
        impl_->simControl->injectCommandAcknowledgeOnly(ackOnly);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectStaleState(bool stale) {
    if (impl_->simControl) {
        impl_->simControl->injectStaleState(stale);
        impl_->syncIfConnected();
    }
}

void S300XComSource::injectUnauthorizedEmissionForTest(bool rogueOn) {
    if (impl_->simControl) {
        impl_->simControl->injectUnauthorizedEmission(rogueOn);
        impl_->syncIfConnected();
    }
}

} // namespace ct::acq
