#pragma once

#include "AcquisitionErrors.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

// ---------------------------------------------------------------------------
// Source & Detector Capabilities and Snapshots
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

} // namespace ct::acq
