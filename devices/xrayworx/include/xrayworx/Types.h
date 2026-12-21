#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "Export.h"

namespace xrayworx {

enum class ErrorCode {
    None,
    InvalidArgument,
    InvalidState,
    Unsupported,
    PermissionDenied,
    Busy,
    SdkUnavailable,
    SdkError,
    Timeout,
    Canceled,
    Disconnected,
    Interlock,
    FlashoverLocked,
    StaleState,
    InternalError
};

struct Result {
    ErrorCode code = ErrorCode::None;
    int nativeCode = 0;
    std::string operation;
    std::string message;

    explicit operator bool() const noexcept { return code == ErrorCode::None; }

    static Result success() { return {}; }
    static Result failure(ErrorCode code, std::string operation, std::string message,
                          int nativeCode = 0) {
        return {code, nativeCode, std::move(operation), std::move(message)};
    }
};

enum class State {
    Disconnected,
    Connecting,
    Ready,
    Maintenance,
    Emitting,
    Faulted
};

// Mirrors XRAYWorXBase::TubeStates
enum class TubeState {
    NotConnected = -1,
    Init = 0,
    WaitingForHardware = 1,
    PreOperational = 2,
    Operational = 3,
    ProcessingAutoFunc = 4,
    LimitedOpNoFilAdj = 5,
    LimitedOpFilAdj = 6,
    WaitingForCentering = 7,
    WaitingForStartUp = 8,
    Error = 65535
};

// Mirrors XRAYWorXBase::AccessStates
enum class AccessState {
    NotSupported = 0,
    Denied = 1,
    ReadOnly = 2,
    ReadWrite = 3
};

// Mirrors XRAYWorXBase::CommandStates
enum class CommandState {
    Ok = 0,
    Acknowledged = 1,
    Busy = 2,
    Warning = 3,
    Error = 65535
};

// Mirrors XRAYWorXBase::XrayOutControls
enum class OutControlMode {
    EmissionCurrent = 0,
    TargetCurrent = 1,
    TargetPower = 2,
    None = 3
};

enum class AutoFunction {
    StartUp,
    Refresh,
    SmartRefresh,
    FilamentAdjust,
    CenterActive,
    CenterAll
};

// Mirrors XRAYWorXBase::CommandActionInfo
enum class ActionInfo {
    Ok = 0,
    Recommended = 1,
    Required = 2
};

struct ConnectionOptions {
    std::string comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    std::string plcIpAddress; // Empty uses ITubeLoaderCOM::DefaultIpAddress->Ip
    std::filesystem::path defaultDataPath;
    std::filesystem::path appDataPath;
    std::filesystem::path userDataPath;
    bool keepDefaultLogging = true;
    // Optional explicit in-proc COM server DLL loaded via DllGetClassObject
    // (used for reg-free / offline FakeCOM contract testing without touching HKLM).
    std::filesystem::path inprocServerDll;
    std::chrono::milliseconds connectTimeout{15000};
    std::chrono::milliseconds commandTimeout{10000};
    std::chrono::milliseconds maintenanceTimeout{300000};
    std::chrono::milliseconds staleThreshold{3000};
};

struct ParameterLimits {
    double minKv = 0.0;
    double maxKv = 0.0;
    double minCurrentMicroAmp = 0.0;
    double maxCurrentMicroAmp = 0.0;
    double minPowerWatts = 0.0;
    double maxPowerWatts = 0.0;
    double maxValidKv = 0.0;
    bool refreshLimitable = false;
    double startUpLimitedKvMin = 0.0;
    double startUpLimitedKvMax = 0.0;
    double refreshLimitedKvMin = 0.0;
    double refreshLimitedKvMax = 0.0;
};

struct DeviceInfo {
    std::string serialNumber;
    std::string ipAddress;
    std::string baseVersion;
    std::string plcVersion;
    std::string dateOfManufacture;
    std::string dateOfInstallation;
    bool simulated = false;
    bool supportsStartUp = false;
    bool supportsRefresh = false;
    bool supportsSmartRefresh = false;
    bool supportsFilamentAdjust = false;
    bool supportsCenterActive = false;
    bool supportsCenterAll = false;
    bool configuredVacuum = false;
    bool configuredCooling1 = false;
    bool configuredCooling2 = false;
    ParameterLimits limits;
};

struct DemandParameters {
    double kv = 0.0;
    double currentMicroAmp = 0.0;
    std::optional<double> targetPowerWatts;
    OutControlMode controlMode = OutControlMode::TargetCurrent;
};

struct MaintenanceOptions {
    AutoFunction kind = AutoFunction::StartUp;
    std::optional<double> limitedKv;
    std::chrono::milliseconds timeout{300000};
    bool noTimeout = false;
};

struct MaintenanceProgress {
    AutoFunction kind = AutoFunction::StartUp;
    bool active = false;
    CommandState commandState = CommandState::Ok;
    double progressPercent = 0.0;
    std::uint32_t errorCode = 0;
    std::string errorMessage;
};

struct Telemetry {
    TubeState tubeState = TubeState::NotConnected;
    bool isInitialized = false;
    bool fresh = false;
    bool hasReadAccess = false;
    bool hasReadWriteAccess = false;
    AccessState hvAccess = AccessState::NotSupported;
    AccessState currentAccess = AccessState::NotSupported;
    AccessState xrayOnAccess = AccessState::NotSupported;
    AccessState xrayOffAccess = AccessState::NotSupported;
    OutControlMode activeControlMode = OutControlMode::TargetCurrent;

    double demandKv = 0.0;
    double plcDemandKv = 0.0;
    double actualKv = 0.0;
    bool hvStable = false;

    double demandCurrentMicroAmp = 0.0;
    double plcDemandCurrentMicroAmp = 0.0;
    double actualCurrentMicroAmp = 0.0;
    bool currentStable = false;

    double demandPowerWatts = 0.0;
    double actualPowerWatts = 0.0;

    bool xrayCommandedOn = false;
    // std::nullopt means feedback cannot be read/verified; never treat as OFF.
    std::optional<bool> xrayActualOn;
    bool xrayReady = false;
    bool xrayReadyWithoutAutoFunc = false;
    bool startupCompleted = false;

    bool interlockOk = false;
    bool vacuumOk = false;
    double vacuumValue = 0.0;
    bool cooling1Ok = false;
    bool cooling2Ok = false;

    std::uint32_t flashoverCount = 0;
    bool isLockingXray = false;
    std::uint32_t statusWord = 0;
    CommandState lastCommandState = CommandState::Ok;

    ActionInfo startUpAction = ActionInfo::Ok;
    ActionInfo refreshAction = ActionInfo::Ok;
    ActionInfo filamentAdjustAction = ActionInfo::Ok;
    ActionInfo centerActiveAction = ActionInfo::Ok;

    std::chrono::system_clock::time_point updatedAt{};
    std::chrono::steady_clock::time_point updatedAtMono{};

    bool confirmedXRayOff() const noexcept {
        return fresh && hasReadAccess && xrayActualOn.has_value() && !(*xrayActualOn);
    }
};

struct Snapshot {
    State state = State::Disconnected;
    DeviceInfo device;
    Telemetry telemetry;
    MaintenanceProgress maintenance;
    Result lastError;
};

enum class EventKind {
    StateChanged,
    TelemetryUpdated,
    MaintenanceProgress,
    Flashover,
    Error
};

struct Event {
    EventKind kind = EventKind::StateChanged;
    State state = State::Disconnected;
    MaintenanceProgress maintenance;
    Result result;
};

struct SimulatedOptions {
    std::string serialNumber = "SIM-XRW300-001";
    std::string ipAddress = "127.0.0.1";
    double minKv = 20.0;
    double maxKv = 300.0;
    double minCurrentMicroAmp = 5.0;
    double maxCurrentMicroAmp = 1000.0;
    double maxPowerWatts = 300.0;
    int commandSettleMs = 15;
    bool failConnect = false;
    bool initialReadAccess = true;
    bool initialWriteAccess = true;
    bool requireStartUpBeforeEmit = true;
};

} // namespace xrayworx
