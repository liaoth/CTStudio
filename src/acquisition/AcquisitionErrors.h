#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <string>
#include <utility>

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

} // namespace ct::acq
