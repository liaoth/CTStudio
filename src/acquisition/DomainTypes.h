#pragma once

#include "DetectorImage.h"
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

using SteadyClock = std::chrono::steady_clock;
using SystemClock = std::chrono::system_clock;

// ---------------------------------------------------------------------------
// Section 2 & 3: Stable Hardware, Pair, and Mechanical Logical Identifiers
// ---------------------------------------------------------------------------

enum class SourceId { S600, S300 };
enum class DetectorId { D4343, DLINE };
enum class PairId { P600_AREA, P600_LINE, P300_AREA, P300_LINE };
enum class AxisId { TR, TX, TY, DX, DY, DZ, SZ, SCX, SCZ, TG };
enum class AuxDeviceId { COL600, FILTER300, SAFETY };

constexpr std::array<PairId, 4> kAllPairs = {
    PairId::P600_AREA, PairId::P600_LINE, PairId::P300_AREA, PairId::P300_LINE};

constexpr std::array<AxisId, 7> kAllAxes = {
    AxisId::TR, AxisId::TX, AxisId::TY, AxisId::DX, AxisId::DY, AxisId::DZ, AxisId::SZ};

// Scan geometry deliberately remains seven-axis. Auxiliary axes are manual only.
constexpr std::array<AxisId, 10> kManualAxes = {
    AxisId::TR, AxisId::TX, AxisId::TY, AxisId::DX, AxisId::DY, AxisId::DZ, AxisId::SZ,
    AxisId::SCX, AxisId::SCZ, AxisId::TG};
inline bool isAuxiliaryAxis(AxisId id) noexcept {
    return id == AxisId::SCX || id == AxisId::SCZ || id == AxisId::TG;
}
inline bool isAngularAxis(AxisId id) noexcept {
    return id == AxisId::TR || id == AxisId::TG;
}

inline const char *toString(SourceId id) noexcept {
    switch (id) {
    case SourceId::S600: return "S600";
    case SourceId::S300: return "S300";
    }
    return "UNKNOWN_SOURCE";
}

inline const char *toString(DetectorId id) noexcept {
    switch (id) {
    case DetectorId::D4343: return "D4343";
    case DetectorId::DLINE: return "DLINE";
    }
    return "UNKNOWN_DETECTOR";
}

inline const char *toString(PairId id) noexcept {
    switch (id) {
    case PairId::P600_AREA: return "P600_AREA";
    case PairId::P600_LINE: return "P600_LINE";
    case PairId::P300_AREA: return "P300_AREA";
    case PairId::P300_LINE: return "P300_LINE";
    }
    return "UNKNOWN_PAIR";
}

inline const char *toString(AxisId id) noexcept {
    switch (id) {
    case AxisId::TR: return "TR";
    case AxisId::TX: return "TX";
    case AxisId::TY: return "TY";
    case AxisId::DX: return "DX";
    case AxisId::DY: return "DY";
    case AxisId::DZ: return "DZ";
    case AxisId::SZ: return "SZ";
    case AxisId::SCX: return "SCX";
    case AxisId::SCZ: return "SCZ";
    case AxisId::TG: return "TG";
    }
    return "UNKNOWN_AXIS";
}

inline SourceId pairSource(PairId pair) noexcept {
    return (pair == PairId::P600_AREA || pair == PairId::P600_LINE)
               ? SourceId::S600
               : SourceId::S300;
}

inline DetectorId pairDetector(PairId pair) noexcept {
    return (pair == PairId::P600_AREA || pair == PairId::P300_AREA)
               ? DetectorId::D4343
               : DetectorId::DLINE;
}

inline bool isLinePair(PairId pair) noexcept {
    return pairDetector(pair) == DetectorId::DLINE;
}

// ---------------------------------------------------------------------------
// Section 6.1: Error, Quality, Command, and Lease Contracts
// ---------------------------------------------------------------------------

enum class ErrorCategory {
    None,
    Transport,
    Protocol,
    Interlock,
    HardwareFault,
    NotReady,
    CapabilityUnsupported,
    InvalidArgument,
    Storage,
    Busy,
    Canceled,
    LeaseConflict,
    PermissionDenied,
    StaleSnapshot,
    Timeout,
    Unknown
};

inline const char *toString(ErrorCategory cat) noexcept {
    switch (cat) {
    case ErrorCategory::None: return "None";
    case ErrorCategory::Transport: return "Transport";
    case ErrorCategory::Protocol: return "Protocol";
    case ErrorCategory::Interlock: return "Interlock";
    case ErrorCategory::HardwareFault: return "HardwareFault";
    case ErrorCategory::NotReady: return "NotReady";
    case ErrorCategory::CapabilityUnsupported: return "CapabilityUnsupported";
    case ErrorCategory::InvalidArgument: return "InvalidArgument";
    case ErrorCategory::Storage: return "Storage";
    case ErrorCategory::Busy: return "Busy";
    case ErrorCategory::Canceled: return "Canceled";
    case ErrorCategory::LeaseConflict: return "LeaseConflict";
    case ErrorCategory::PermissionDenied: return "PermissionDenied";
    case ErrorCategory::StaleSnapshot: return "StaleSnapshot";
    case ErrorCategory::Timeout: return "Timeout";
    case ErrorCategory::Unknown: return "Unknown";
    }
    return "Unknown";
}

struct ErrorInfo {
    ErrorCategory category = ErrorCategory::None;
    int nativeCode = 0;
    std::string deviceId;
    std::string operation;
    std::string message;
    std::string suggestedAction;
    bool requiresFieldAttention = false;

    bool ok() const noexcept { return category == ErrorCategory::None; }
    explicit operator bool() const noexcept { return ok(); }

    static ErrorInfo none() { return {}; }
    static ErrorInfo make(ErrorCategory cat, std::string dev, std::string op,
                          std::string msg, int native = 0,
                          bool fieldAttention = false,
                          std::string suggestion = {}) {
        return {cat, native, std::move(dev), std::move(op), std::move(msg),
                std::move(suggestion), fieldAttention};
    }
};

enum class CommandStatus {
    Accepted,
    Succeeded,
    Rejected,
    Failed,
    Canceled
};

struct CommandResult {
    CommandStatus status = CommandStatus::Succeeded;
    std::uint64_t commandId = 0;
    ErrorInfo error;

    bool ok() const noexcept {
        return (status == CommandStatus::Succeeded ||
                status == CommandStatus::Accepted) &&
               error.ok();
    }
    explicit operator bool() const noexcept { return ok(); }

    static CommandResult success(std::uint64_t cmdId = 0) {
        return {CommandStatus::Succeeded, cmdId, ErrorInfo::none()};
    }
    static CommandResult accepted(std::uint64_t cmdId = 0) {
        return {CommandStatus::Accepted, cmdId, ErrorInfo::none()};
    }
    static CommandResult rejected(ErrorInfo err, std::uint64_t cmdId = 0) {
        return {CommandStatus::Rejected, cmdId, std::move(err)};
    }
    static CommandResult failed(ErrorInfo err, std::uint64_t cmdId = 0) {
        return {CommandStatus::Failed, cmdId, std::move(err)};
    }
    static CommandResult canceled(std::string dev, std::string op,
                                  std::uint64_t cmdId = 0) {
        return {CommandStatus::Canceled, cmdId,
                ErrorInfo::make(ErrorCategory::Canceled, std::move(dev),
                                std::move(op), "Command canceled")};
    }
};

enum class DataQuality { Fresh, Stale, Unknown };

inline const char *toString(DataQuality q) noexcept {
    switch (q) {
    case DataQuality::Fresh: return "Fresh";
    case DataQuality::Stale: return "Stale";
    case DataQuality::Unknown: return "Unknown";
    }
    return "Unknown";
}

enum class ConnectionState {
    Disconnected,
    Connecting,
    Connected,
    Faulted
};

struct DeviceIdentity {
    std::string logicalId;
    std::string vendor;
    std::string model;
    std::string serialNumber;
    std::string sdkOrFirmwareVersion;
    bool simulated = false;
    bool hardwareConfirmed = false;
};

struct DeviceLease {
    std::uint64_t leaseId = 0;
    std::uint64_t pairGeneration = 0;
    PairId pair = PairId::P300_AREA;
    std::string ownerId; // e.g. runId or "manual" or "maintenance"
    bool allowXRay = false;
    bool allowDetector = false;
    bool allowMotion = false;
    std::uint64_t switchGeneration = 0;

    bool valid() const noexcept { return leaseId != 0 && pairGeneration != 0; }
};

struct CommandRequest {
    std::uint64_t commandId = 0;
    std::string deviceId;
    std::string runId;
    DeviceLease lease;
    std::chrono::milliseconds timeout{10000};
    std::function<bool()> isCanceled;
};

// ---------------------------------------------------------------------------
// Section 7.1: System State Machine & Run State Machine
// ---------------------------------------------------------------------------

enum class SystemState {
    Unconfigured,
    Idle,
    Preparing,
    Acquiring,
    Maintenance,
    Stopping,
    Switching,
    FaultLocked
};

inline const char *toString(SystemState s) noexcept {
    switch (s) {
    case SystemState::Unconfigured: return "Unconfigured";
    case SystemState::Idle: return "Idle";
    case SystemState::Preparing: return "Preparing";
    case SystemState::Acquiring: return "Acquiring";
    case SystemState::Maintenance: return "Maintenance";
    case SystemState::Stopping: return "Stopping";
    case SystemState::Switching: return "Switching";
    case SystemState::FaultLocked: return "FaultLocked";
    }
    return "Unknown";
}

enum class RunState {
    Draft,
    Validated,
    Preparing,
    Running,
    Pausing,
    Paused,
    Finalizing,
    Completed,
    Aborted,
    Failed,
    Interrupted
};

inline const char *toString(RunState s) noexcept {
    switch (s) {
    case RunState::Draft: return "Draft";
    case RunState::Validated: return "Validated";
    case RunState::Preparing: return "Preparing";
    case RunState::Running: return "Running";
    case RunState::Pausing: return "Pausing";
    case RunState::Paused: return "Paused";
    case RunState::Finalizing: return "Finalizing";
    case RunState::Completed: return "Completed";
    case RunState::Aborted: return "Aborted";
    case RunState::Failed: return "Failed";
    case RunState::Interrupted: return "Interrupted";
    }
    return "Unknown";
}

enum class UserRole {
    Operator,
    MaintenanceEngineer,
    Admin
};

inline const char *toString(UserRole role) noexcept {
    switch (role) {
    case UserRole::Operator: return "Operator";
    case UserRole::MaintenanceEngineer: return "Engineer";
    case UserRole::Admin: return "Admin";
    }
    return "Operator";
}

// ---------------------------------------------------------------------------
// Device Capabilities & Snapshots
// ---------------------------------------------------------------------------

enum class FocalSpot { Small, Large };

inline const char *toString(FocalSpot f) noexcept {
    return f == FocalSpot::Small ? "Small" : "Large";
}

enum class SourceCommandState {
    Idle,
    Acknowledged,
    Busy,
    Warning,
    Error,
    OK
};

enum class SourceMaintenanceKind {
    StartUp,
    SmartRefresh,
    FilamentAdjust,
    CenterActive,
    Refresh,
    CenterAll
};

inline const char *toString(SourceMaintenanceKind k) noexcept {
    switch (k) {
    case SourceMaintenanceKind::StartUp: return "StartUp";
    case SourceMaintenanceKind::Refresh: return "Refresh";
    case SourceMaintenanceKind::SmartRefresh: return "SmartRefresh";
    case SourceMaintenanceKind::FilamentAdjust: return "FilamentAdjust";
    case SourceMaintenanceKind::CenterActive: return "CenterActive";
    case SourceMaintenanceKind::CenterAll: return "CenterAll";
    }
    return "Unknown";
}

enum class SourceOutControlMode {
    EmissionCurrent,
    TargetCurrent,
    TargetPower,
    None
};

inline const char *toString(SourceOutControlMode m) noexcept {
    switch (m) {
    case SourceOutControlMode::EmissionCurrent: return "EmissionCurrent";
    case SourceOutControlMode::TargetCurrent: return "TargetCurrent";
    case SourceOutControlMode::TargetPower: return "TargetPower";
    case SourceOutControlMode::None: return "None";
    }
    return "Unknown";
}

enum class SourceTubeState {
    NotConnected,
    Init,
    WaitingForHardware,
    PreOperational,
    Operational,
    ProcessingAutoFunc,
    LimitedOpNoFilAdj,
    LimitedOpFilAdj,
    WaitingForCentering,
    WaitingForStartUp,
    Error
};

inline const char *toString(SourceTubeState s) noexcept {
    switch (s) {
    case SourceTubeState::NotConnected: return "NotConnected";
    case SourceTubeState::Init: return "Init";
    case SourceTubeState::WaitingForHardware: return "WaitingForHardware";
    case SourceTubeState::PreOperational: return "PreOperational";
    case SourceTubeState::Operational: return "Operational";
    case SourceTubeState::ProcessingAutoFunc: return "ProcessingAutoFunc";
    case SourceTubeState::LimitedOpNoFilAdj: return "LimitedOpNoFilAdj";
    case SourceTubeState::LimitedOpFilAdj: return "LimitedOpFilAdj";
    case SourceTubeState::WaitingForCentering: return "WaitingForCentering";
    case SourceTubeState::WaitingForStartUp: return "WaitingForStartUp";
    case SourceTubeState::Error: return "Error";
    }
    return "Unknown";
}

enum class SourceActionInfo {
    Ok,
    Recommended,
    Required
};

inline const char *toString(SourceActionInfo a) noexcept {
    switch (a) {
    case SourceActionInfo::Ok: return "Ok";
    case SourceActionInfo::Recommended: return "Recommended";
    case SourceActionInfo::Required: return "Required";
    }
    return "Unknown";
}

enum class SourceAccessState {
    NotSupported,
    Denied,
    ReadOnly,
    ReadWrite
};

inline const char *toString(SourceAccessState a) noexcept {
    switch (a) {
    case SourceAccessState::NotSupported: return "NotSupported";
    case SourceAccessState::Denied: return "Denied";
    case SourceAccessState::ReadOnly: return "ReadOnly";
    case SourceAccessState::ReadWrite: return "ReadWrite";
    }
    return "Unknown";
}

struct FocalSpotCurveLimit {
    FocalSpot spot = FocalSpot::Small;
    double minKv = 20.0;
    double maxKv = 300.0;
    double minMicroAmp = 10.0;
    double maxMicroAmp = 1000.0;
    double maxPowerWatts = 300.0;
};

struct SourceCapabilities {
    bool known = false;
    bool supportsFocusSelection = false;
    bool supportsStartup = false;
    bool supportsSmartRefresh = false;
    bool supportsFilamentAdjust = false;
    bool supportsCenterActive = false;
    bool supportsKeepOnBetweenProjections = false;
    std::vector<FocalSpotCurveLimit> focusLimits;

    bool supportsRefresh = false;
    bool supportsCenterAll = false;
    bool configuredVacuum = false;
    bool configuredCooling1 = false;
    bool configuredCooling2 = false;
    bool refreshLimitable = false;
    double minPowerWatts = 0.0;
    double maxPowerWatts = 0.0;
    double maxValidKv = 0.0;
    double startUpLimitedKvMin = 0.0;
    double startUpLimitedKvMax = 0.0;
    double refreshLimitedKvMin = 0.0;
    double refreshLimitedKvMax = 0.0;
};

struct SourceSnapshot {
    DeviceIdentity identity;
    SourceCapabilities capabilities;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};

    bool hasReadAccess = false;
    bool hasReadWriteAccess = false;
    bool startupCompleted = false;
    bool vacuumOk = false;
    bool sourceInterlockOk = false;

    double demandKv = 0.0;
    double actualKv = 0.0;
    double demandMicroAmp = 0.0;
    double actualMicroAmp = 0.0;

    FocalSpot demandFocus = FocalSpot::Small;
    FocalSpot actualFocus = FocalSpot::Small;

    bool xrayCommandedOn = false;
    std::optional<bool> xrayActualOn; // nullopt when feedback unavailable/unknown!
    bool xrayReady = false;

    std::uint32_t flashoverCount = 0;
    bool isLockingXray = false;

    SourceCommandState commandState = SourceCommandState::Idle;
    int progressPercent = 0;
    ErrorInfo lastError;

    // Extended telemetry & diagnostics (appended at end to preserve aggregate init compatibility)
    std::string ipAddress;
    std::string baseVersion;
    std::string plcVersion;
    std::string dateOfManufacture;
    std::string dateOfInstallation;

    SourceTubeState tubeState = SourceTubeState::NotConnected;
    SourceOutControlMode activeControlMode = SourceOutControlMode::TargetCurrent;
    SourceAccessState hvAccess = SourceAccessState::NotSupported;
    SourceAccessState currentAccess = SourceAccessState::NotSupported;
    SourceAccessState xrayOnAccess = SourceAccessState::NotSupported;
    SourceAccessState xrayOffAccess = SourceAccessState::NotSupported;

    double plcDemandKv = 0.0;
    double plcDemandMicroAmp = 0.0;
    double demandPowerWatts = 0.0;
    double actualPowerWatts = 0.0;
    bool hvStable = false;
    bool currentStable = false;
    bool xrayReadyWithoutAutoFunc = false;

    double vacuumValue = 0.0;
    bool cooling1Ok = false;
    bool cooling2Ok = false;
    std::uint32_t statusWord = 0;

    SourceActionInfo startUpAction = SourceActionInfo::Ok;
    SourceActionInfo refreshAction = SourceActionInfo::Ok;
    SourceActionInfo filamentAdjustAction = SourceActionInfo::Ok;
    SourceActionInfo centerActiveAction = SourceActionInfo::Ok;

    bool maintenanceActive = false;
    SourceMaintenanceKind activeMaintenanceKind = SourceMaintenanceKind::StartUp;
    std::string maintenanceErrorMessage;
    bool allowTubeInterlockWithoutSafetyIo = false;

    bool confirmedXRayOff() const noexcept {
        return connection == ConnectionState::Connected &&
               quality == DataQuality::Fresh &&
               xrayActualOn.has_value() && !(*xrayActualOn);
    }

    bool tubeHardwareInterlockReady() const noexcept {
        if (!identity.hardwareConfirmed || connection != ConnectionState::Connected ||
            quality != DataQuality::Fresh) {
            return false;
        }
        if (!sourceInterlockOk || isLockingXray) {
            return false;
        }
        if (capabilities.configuredVacuum && !vacuumOk) {
            return false;
        }
        if (capabilities.configuredCooling1 && !cooling1Ok) {
            return false;
        }
        if (capabilities.configuredCooling2 && !cooling2Ok) {
            return false;
        }
        return true;
    }
};

enum class TriggerMode { FreeRunning, SoftwareHandshake, ExternalHardware };
enum class QueuePolicy { Lossless, LatestPreview };

enum class DetectorCalibrationStage {
    Idle,
    Preparing,
    AwaitingXRayOn,
    FlatField,
    AwaitingXRayOff,
    DarkField,
    Completed,
    Canceled,
    Failed
};

inline const char *toString(DetectorCalibrationStage s) noexcept {
    switch (s) {
    case DetectorCalibrationStage::Idle: return "Idle";
    case DetectorCalibrationStage::Preparing: return "Preparing";
    case DetectorCalibrationStage::AwaitingXRayOn: return "AwaitingXRayOn";
    case DetectorCalibrationStage::FlatField: return "FlatField";
    case DetectorCalibrationStage::AwaitingXRayOff: return "AwaitingXRayOff";
    case DetectorCalibrationStage::DarkField: return "DarkField";
    case DetectorCalibrationStage::Completed: return "Completed";
    case DetectorCalibrationStage::Canceled: return "Canceled";
    case DetectorCalibrationStage::Failed: return "Failed";
    }
    return "Unknown";
}

enum class DetectorTemplateKind { Offset, Gain, Defect };

inline const char *toString(DetectorTemplateKind k) noexcept {
    switch (k) {
    case DetectorTemplateKind::Offset: return "Offset";
    case DetectorTemplateKind::Gain: return "Gain";
    case DetectorTemplateKind::Defect: return "Defect";
    }
    return "Unknown";
}

struct DetectorCalibrationInfo {
    bool available = false;
    int nativeCode = 0;
    double offsetMedian = 0.0;
    double gainMedian = 0.0;
    std::uint64_t vendorTimestamp = 0;
};

struct DetectorCalibrationProgress {
    DetectorCalibrationStage stage = DetectorCalibrationStage::Idle;
    int completedFrames = 0;
    int totalFrames = 0;
    bool isGainCalibration = false;
};

struct DetectorModeCap {
    int modeId = 0;
    std::string name;
    int width = 0;
    int height = 0;     // For line detector: number of detector rows (e.g. 1 or multi-row)
    int channels = 0;   // For line detector: pixels per line
    int binX = 1;
    int binY = 1;
    int validBits = 16;
    double minRateHz = 0.5;
    double maxRateHz = 30.0;
    double nominalRateHz = 10.0;
    bool continuousSupported = true;
    std::vector<TriggerMode> supportedTriggers;
    double analogGain = 0.0;
};

struct DetectorCapabilities {
    bool known = false;
    bool isLineDetector = false;
    bool supportsExposureTime = false;
    bool supportsHardwareTriggerId = false;
    bool supportsDeviceTimestamp = false;
    bool supportsInternalOffsetCal = false;
    bool supportsInternalGainCal = false;
    std::vector<DetectorModeCap> modes;
};

struct CorrectionState {
    bool rawUncorrected = false;
    bool hardwareOffset = false;
    bool hardwareGain = false;
    bool hardwareDefect = false;
    bool hostDarkSubtracted = false;
    bool hostGainNormalized = false;
};

inline constexpr std::size_t areaReceiveBytes = 1ULL << 30;
inline constexpr std::size_t areaReceiveFrames(int width, int height) {
    if (width <= 0 || height <= 0) return 0;
    return areaReceiveBytes / (std::uint64_t(width) * height * sizeof(std::uint16_t));
}

struct DetectorConfigureParams {
    int modeId = 0;
    TriggerMode trigger = TriggerMode::FreeRunning;
    double rateHz = 10.0; // FPS for area, LineRate Hz for line
    std::uint64_t targetCount = 0; // 0 = continuous until stopped
    QueuePolicy policy = QueuePolicy::Lossless;
    std::size_t maxQueueItems = 32;
    std::size_t maxQueueBytes = 256ULL * 1024ULL * 1024ULL;
    bool areaReceiveQueue = false; // D4343 run service only. Other clients keep their own budgets.
    bool enableOffsetCorr = true;
    bool enableGainCorr = true;
    bool enableDefectCorr = true;
};

struct DetectorSnapshot {
    DeviceIdentity identity;
    DetectorCapabilities capabilities;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};

    bool acquiring = false;
    bool calibrating = false;
    std::uint64_t acquisitionEpoch = 0;
    // Monotonic across connect/configure/start attempts; unlike the active epoch,
    // this is not reset by stop. Zero means this adapter does not expose it.
    std::uint64_t contextRevision = 0;
    DetectorConfigureParams activeConfig;
    CorrectionState correctionState;
    bool internalCalibrationAvailable = false;
    std::string description;
    int selectedModeId = 0;
    DetectorCalibrationInfo calibrationInfo;
    DetectorCalibrationProgress calibrationProgress;
    bool supportsTemplateManagement = false;
    double temperatureCelsius = 25.0;

    std::uint64_t receivedCount = 0;
    std::uint64_t deliveredCount = 0;
    std::uint64_t droppedCount = 0;
    std::uint64_t lastFrameSequence = 0;
    std::size_t peakQueuedItems = 0;
    bool recordingFifo = false;
    std::size_t queuedItems = 0;
    std::size_t queuedBytes = 0;
    ErrorInfo lastError;
};

// ---------------------------------------------------------------------------
// Section 3: 7-Axis Motion, Collimator (COL600), Filter (FILTER300), Safety
// ---------------------------------------------------------------------------

struct AxisConfig {
    AxisId id = AxisId::TR;
    std::string unit = "mm";
    bool configured = false;
    int controllerChannel = -1;
    int directionSign = 1;
    double pulsesPerUnit = 1000.0;
    double minSoftLimit = -500.0;
    double maxSoftLimit = 500.0;
    double maxVelocity = 50.0;
    double maxAcceleration = 200.0;
    double inPositionTolerance = 0.01;
    int settleTimeMs = 50;
    bool unlimitedRotarySlipRing = false; // H07: slip-ring vs cable unwind limit
};

struct AxisState {
    AxisId id = AxisId::TR;
    bool configured = false;
    bool enabled = false;
    bool homed = false;
    bool moving = false;
    bool inPosition = false;
    bool negHardLimit = false;
    bool posHardLimit = false;
    bool faulted = false;
    double position = 0.0;        // Continuous accumulated position (deg or mm)
    double displayAngleDeg = 0.0; // For TR: normalized [0, 360) display only
    double targetPosition = 0.0;
    double velocity = 0.0;
    double followingError = 0.0;
    std::string faultCode;
    bool ready = false;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};
    std::optional<bool> negativeSoftLimit;
    std::optional<bool> positiveSoftLimit;
    std::optional<bool> negativeHardLimit;
    std::optional<bool> positiveHardLimit;
    std::optional<bool> negativeDirectionAllowed;
    std::optional<bool> positiveDirectionAllowed;
    bool supportsHome = false;
    bool supportsNcReset = false;
    bool stopConfirmed = false;
    std::string statusDetail;
};

struct PlcSignalState {
    std::optional<bool> value;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};
    std::string node;
    std::string error;

    bool fresh(std::chrono::milliseconds maxAge = std::chrono::milliseconds(2500)) const noexcept {
        return value.has_value() && quality == DataQuality::Fresh &&
               updatedAt != SteadyClock::time_point{} &&
               SteadyClock::now() - updatedAt <= maxAge;
    }
    bool normal(std::chrono::milliseconds maxAge = std::chrono::milliseconds(2500)) const noexcept {
        return fresh(maxAge) && *value;
    }
};

struct PlcMotionSafetySnapshot {
    bool configured = false;
    PlcSignalState doorClosed;
    PlcSignalState doorKeyPermit;
    PlcSignalState emergencyStopReleased;
    PlcSignalState emergencyLimitReleased;
    PlcSignalState interlockReady;
    bool motionAllowed() const noexcept {
        return configured && doorClosed.normal() && doorKeyPermit.normal() &&
               emergencyStopReleased.normal() && emergencyLimitReleased.normal() &&
               interlockReady.normal();
    }
};

struct SzDzLinkageTrajectory {
    std::string trajectoryVersion = "v1";
    double szStartMm = 0.0;
    double szEndMm = 100.0;
    double dzStartMm = 0.0;
    double dzEndMm = 100.0;
    double validSzStartMm = 5.0;
    double validSzEndMm = 95.0;
    double velocityMmPerSec = 20.0;
    double accelerationMmPerSec2 = 100.0;
    double maxSyncErrorMm = 0.25;
    double triggerPitchMm = 0.2;
};

struct TrContinuousTriggerPlan {
    double startAngleDeg = 0.0;
    double validStartAngleDeg = 2.0;
    double validEndAngleDeg = 362.0;
    double stopAngleDeg = 364.0;
    std::uint32_t projectionCount = 360;
    double angularVelocityDegPerSec = 10.0;
};

struct MotionEnvelope {
    double minSafeDetectorY_S600 = 300.0;
    double minSafeDetectorY_S300 = 150.0;
    double minSzMm = 0.0;
    double maxSzMm = 600.0;
    double minDzMm = 0.0;
    double maxDzMm = 600.0;
    double maxSzDzDifferentialMm = 250.0; // Shared carriage mechanical envelope
};

struct MotionSnapshot {
    DeviceIdentity identity;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};
    bool supportsSynchronizedSzDz = false;
    bool supportsHardwareEncoderTrigger = false;
    bool trajectoryActive = false;
    bool encoderTriggerArmed = false;
    std::uint64_t emittedTriggerCount = 0;
    std::array<AxisState, 7> axes{};
    std::array<AxisState, 3> auxiliaryAxes{};
    PlcMotionSafetySnapshot plcSafety;
    bool supportsManualSzDzCoupling = false;
    bool szDzCoupled = false;
    bool szDzCouplingOwned = false;
    bool szDzCouplingAvailable = false;
    bool szDzConfirmationRequired = false; // PLC already coupled, no authority in this session.
    std::string szDzCouplingBlockReason;
    bool controlEnabled = false;
    std::uint64_t connectionEpoch = 0;
    bool reconnectPending = false;
    bool monitoringDegraded = false;
    bool commandStateUnknown = false;
    std::uint64_t reconnectAttempts = 0;
    std::uint64_t readTimeoutCount = 0;
    std::int64_t lastReadLatencyMs = 0;
    std::string connectionDetail;
    ErrorInfo lastError;

    const AxisState *axis(AxisId id) const noexcept {
        for (const auto &a : axes) {
            if (a.id == id) return &a;
        }
        for (const auto &a : auxiliaryAxes) {
            if (a.id == id) return &a;
        }
        return nullptr;
    }
    bool allAxesStopped() const noexcept {
        if (connection != ConnectionState::Connected || quality != DataQuality::Fresh) {
            return false;
        }
        for (const auto &a : axes) {
            if (a.moving) return false;
        }
        return !trajectoryActive;
    }
};

struct CollimatorSnapshot {
    DeviceIdentity identity;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};
    bool supported = false;
    bool inPosition = false;
    bool moving = false;
    bool faulted = false;
    double targetHorizontalMm = 0.0;
    double actualHorizontalMm = 0.0;
    double targetVerticalMm = 0.0;
    double actualVerticalMm = 0.0;
    ErrorInfo lastError;
};

struct FilterSlotInfo {
    int slotIndex = 0;
    std::string label;
    std::string material;
    double thicknessMm = 0.0;
    double positionDeg = 0.0;
};

struct FilterSnapshot {
    DeviceIdentity identity;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};
    bool supported = false;
    bool inPosition = false;
    bool busy = false;
    bool faulted = false;
    int targetSlot = 0;
    int actualSlot = 0;
    std::vector<FilterSlotInfo> slotsInfo;
    ErrorInfo lastError;
};

struct InterlockSnapshot {
    DeviceIdentity identity;
    ConnectionState connection = ConnectionState::Disconnected;
    DataQuality quality = DataQuality::Unknown;
    SteadyClock::time_point updatedAt{};

    bool doorClosedAndLocked = false;
    bool emergencyStopReleased = false;
    bool coolingOk = false;
    bool warningLampHealthy = false;
    bool dualSourceHardwareInterlockOk = false;
    ErrorInfo lastError;

    bool allClear() const noexcept {
        return connection == ConnectionState::Connected &&
               quality == DataQuality::Fresh &&
               doorClosedAndLocked &&
               emergencyStopReleased &&
               coolingOk &&
               warningLampHealthy &&
               dualSourceHardwareInterlockOk &&
               lastError.ok();
    }
};

// ---------------------------------------------------------------------------
// Section 6.3: ImageFrame, LineBlock, Timing, and Sample Association
// ---------------------------------------------------------------------------

enum class PixelFormat { Mono16LittleEndian };

enum class TimestampOrigin {
    HostReceiptOnly,
    ControllerSynchronized,
    DeviceHardwareClock
};

struct DataIdentity {
    std::string runId;
    PairId pairId = PairId::P300_AREA;
    DetectorId detectorId = DetectorId::D4343;
    std::uint64_t acquisitionEpoch = 0;
    std::uint64_t sequence = 0; // 1-based within epoch
    std::optional<std::uint64_t> deviceHardwareSequence;
};

struct SampleTiming {
    std::optional<std::uint64_t> deviceClockTicks;
    SteadyClock::time_point hostMonotonic{};
    SystemClock::time_point hostUtc{};
    TimestampOrigin origin = TimestampOrigin::HostReceiptOnly;
    bool timeSynchronized = false;
};

enum class AssociationKind {
    StaticPosition,
    StepSettledEncoder,
    HardwareTriggerId,
    VerifiedEncoderSequence,
    BestEffortOrder
};

struct SampleAssociation {
    std::optional<std::uint64_t> triggerId;
    std::optional<double> actualAngleDeg;
    std::optional<double> actualSzMm;
    std::optional<double> actualDzMm;
    double exposureAngleSpanDeg = 0.0;
    AssociationKind kind = AssociationKind::StaticPosition;
    bool trusted = false;
};

struct AcquisitionContext {
    double actualKv = 0.0;
    double actualMicroAmp = 0.0;
    bool xrayReadyThroughout = true;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 0;
    double collimatorHorizMm = 0.0;
    double collimatorVertMm = 0.0;
    std::string geometryVersion;
    std::string calibrationVersion;
    std::string pairProfileVersion;
};

struct ImageFrame {
    DataIdentity identity;
    int width = 0;
    int height = 0;
    std::size_t strideBytes = 0;
    int validBits = 16;
    PixelFormat format = PixelFormat::Mono16LittleEndian;
    SampleTiming timing;
    SampleAssociation association;
    AcquisitionContext context;
    CorrectionState corrections;
    bool valid = true;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
    bool recordingOverflowAfter = false;
    DetectorImageMap imageMap;
    // Transient full detector frame for the preview calibration worker only.
    std::shared_ptr<const std::vector<std::uint16_t>> previewSource;
};

struct LineSampleMeta {
    std::uint64_t lineSequence = 0;
    std::optional<std::uint64_t> triggerId;
    std::optional<double> actualSzMm;
    std::optional<double> actualDzMm;
    std::optional<double> actualAngleDeg;
    bool valid = true;
};

struct LineBlock {
    DataIdentity identity;
    std::uint64_t startLineSequence = 0; // 1-based line sequence
    int lineCount = 0;
    int channels = 0;
    int detectorRows = 1; // Preserve multi-row structure if > 1
    std::size_t strideBytes = 0;
    int validBits = 16;
    PixelFormat format = PixelFormat::Mono16LittleEndian;
    SampleTiming timing;
    AcquisitionContext context;
    CorrectionState corrections;
    bool valid = true;
    std::vector<LineSampleMeta> perLineAssociation;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
};

// ---------------------------------------------------------------------------
// Section 8 & 10: Geometry, Calibration, PairProfile, ScanRecipe, RunSummary
// ---------------------------------------------------------------------------

struct GeometryConfig {
    bool operator==(const GeometryConfig &) const = default;
    std::string version = "geom-v1";
    PairId pair = PairId::P300_AREA;
    double sodMm = 200.0; // Source-to-Object Distance
    double sddMm = 800.0; // Source-to-Detector Distance
    double pixelPitchHorizMm = 0.150;
    double pixelPitchVertMm = 0.150;
    double centerOfRotationOffsetPx = 0.0;
    double detectorTiltDeg = 0.0;
    double detectorOffsetXMm = 0.0;
    bool calibratedAndVerified = true;
};

struct CalibrationRecord {
    bool operator==(const CalibrationRecord &) const = default;
    std::string version = "cal-v1";
    PairId pair = PairId::P300_AREA;
    std::string sourceSerial;
    std::string detectorSerial;
    int detectorModeId = 0;
    int binX = 1;
    int binY = 1;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 0;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;
    double referenceKv = 120.0;
    double kvTolerance = 30.0;
    bool hasDarkReference = true;
    bool hasFlatReference = true;
    bool valid = true;
    std::string darkDigestSha256 = "sim-dark-sha256-0001";
    std::string flatDigestSha256 = "sim-flat-sha256-0001";
    SystemClock::time_point createdAt{};
};

struct PairProfile {
    bool operator==(const PairProfile &) const = default;
    PairId pair = PairId::P300_AREA;
    std::string profileVersion = "pair-v1";
    std::string expectedSourceSerial;
    std::string expectedDetectorSerial;
    double defaultKv = 120.0;
    double defaultMicroAmp = 150.0;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 1;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;
    int detectorModeId = 0;
    double defaultRateHz = 10.0;
    double safeParkDxMm = 0.0;
    double activeBeamDxMm = 0.0;
    std::string geometryVersion = "geom-v1";
    std::string calibrationVersion = "cal-v1";
};

enum class ScanKind {
    AreaPreview,
    AreaDR,
    LineDR,
    AreaStepCT,
    AreaContinuousCT,
    LineCT
};

inline const char *toString(ScanKind k) noexcept {
    switch (k) {
    case ScanKind::AreaPreview: return "AreaPreview";
    case ScanKind::AreaDR: return "AreaDR";
    case ScanKind::LineDR: return "LineDR";
    case ScanKind::AreaStepCT: return "AreaStepCT";
    case ScanKind::AreaContinuousCT: return "AreaContinuousCT";
    case ScanKind::LineCT: return "LineCT";
    }
    return "Unknown";
}

struct ScanRecipe {
    std::string recipeId = "recipe-default";
    std::uint32_t recipeVersion = 0;
    std::string approvedBy;
    std::string name = "默认采集配方";
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;

    // Source parameters
    double tubeKv = 120.0;
    double tubeMicroAmp = 150.0;
    FocalSpot focalSpot = FocalSpot::Small;
    int filterSlot = 1;
    double collimatorHorizMm = 100.0;
    double collimatorVertMm = 100.0;

    // Detector parameters
    int detectorModeId = 0;
    double rateHz = 10.0;
    TriggerMode trigger = TriggerMode::FreeRunning;

    // Area DR parameters
    std::uint32_t frameCount = 1;
    std::uint32_t averageFrames = 1; // >1 generates derived averaged image
    bool savePreviewData = false;

    // Line DR parameters (SZ/DZ coordinated)
    SzDzLinkageTrajectory lineTrajectory;
    double objectSamplePitchMm = 0.2;
    bool stitchReverseDirection = false;

    // CT parameters (Step / Continuous / Line CT)
    double startAngleDeg = 0.0;
    double scanSpanDeg = 360.0;
    std::uint32_t projectionCount = 36;
    int rotationDirection = 1; // +1 or -1
    std::uint32_t framesPerProjection = 1;
    int settleTimeMs = 20;
    std::uint32_t discardFrames = 0; // Lag dummy frames discarded per step
    double detectorOffsetXMm = 0.0;
    bool keepXRayOnBetweenSteps = false; // Conservative false by default!
    double continuousAngularVelDegPerSec = 30.0;
    std::vector<double> explicitAnglesDeg; // Empty = uniform start + i * span / N

    // Multi-slice Line CT parameters
    std::vector<double> slicePositionsMm = {50.0};
    std::uint32_t linesPerAngle = 1;

    // Output
    std::filesystem::path projectRoot;
};

struct RunCounts {
    std::uint64_t plannedSamples = 0;
    std::optional<std::uint64_t> hardwareTriggers;
    std::uint64_t receivedSamples = 0;
    std::uint64_t persistedSamples = 0;
    std::uint64_t previewDroppedSamples = 0;
};

struct RunSummary {
    std::string runId;
    std::string recipeName;
    PairId pair = PairId::P300_AREA;
    ScanKind kind = ScanKind::AreaDR;
    RunState state = RunState::Draft;
    RunCounts counts;
    std::filesystem::path runDirectory;
    SystemClock::time_point startedAt{};
    SystemClock::time_point finishedAt{};
    std::string terminationReason;
    ErrorInfo terminalError;
};

// ---------------------------------------------------------------------------
// Section 11: Alarm & Audit Records
// ---------------------------------------------------------------------------

enum class AlarmSeverity { Info, Warning, Error, Critical };

struct AlarmRecord {
    std::uint64_t alarmId = 0;
    AlarmSeverity severity = AlarmSeverity::Warning;
    std::string deviceId;
    std::string runId;
    std::uint64_t commandId = 0;
    int sourceCode = 0;
    std::string message;
    SystemClock::time_point firstSeen{};
    SystemClock::time_point lastSeen{};
    std::uint32_t occurrences = 1;
    bool active = true;
    bool acknowledged = false;
    std::string acknowledgedBy;
    SystemClock::time_point acknowledgedAt{};
};

struct AuditRecord {
    std::uint64_t sequence = 0;
    SystemClock::time_point timestamp{};
    std::string actorUserId;
    std::string actorRole;
    std::string category;
    std::string deviceId;
    std::string runId;
    std::uint64_t commandId = 0;
    std::string action;
    std::string details;
    bool succeeded = true;
};

} // namespace ct::acq
