#pragma once

#include "AcquisitionErrors.h"

#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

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
    bool supportsFreeRunningMove = false;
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
    bool verifiedSzDzLink() const noexcept {
        if (!szDzCouplingOwned || !szDzCoupled || !szDzCouplingAvailable ||
            szDzConfirmationRequired || quality != DataQuality::Fresh ||
            connection != ConnectionState::Connected) return false;
        for (auto id : {AxisId::SZ, AxisId::DZ}) {
            const auto *a = axis(id);
            if (!a || !a->configured || !a->enabled || a->faulted ||
                a->quality != DataQuality::Fresh) return false;
        }
        return true;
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

// Relative commands must still start at the geometry approved during preflight.
struct FlightOrigin {
    double tr, tx, sz, dz;
    bool linked;
    static std::optional<FlightOrigin> capture(const MotionSnapshot &s) {
        const auto *tr=s.axis(AxisId::TR), *tx=s.axis(AxisId::TX);
        const auto *sz=s.axis(AxisId::SZ), *dz=s.axis(AxisId::DZ);
        if (!tr || !tx || !sz || !dz) return {};
        return FlightOrigin{tr->position,tx->position,sz->position,dz->position,s.verifiedSzDzLink()};
    }
    template<class WithinTolerance>
    bool matches(const MotionSnapshot &s, WithinTolerance within, double rotation=0, double lift=0) const {
        if (s.szDzConfirmationRequired || s.szDzCoupled!=linked || s.szDzCouplingOwned!=linked ||
            (linked && !s.verifiedSzDzLink())) return false;
        const auto at=[&](AxisId id,double target) {
            const auto *a=s.axis(id);
            return a && a->quality==DataQuality::Fresh && a->configured && a->enabled && a->homed &&
                   !a->faulted && !a->moving && a->inPosition && within(id,a->position-target);
        };
        return at(AxisId::TR,tr+rotation) && at(AxisId::TX,tx) &&
               at(AxisId::SZ,sz+lift) && at(AxisId::DZ,dz+lift);
    }
};

struct FreeRunningMove {
    std::uint64_t connectionEpoch;
    double rotationDeg, liftMm, durationSec;
    double rampSec = 0;
    std::optional<FlightOrigin> origin;
    double equivalentCruiseSec() const { return durationSec - rampSec * 0.5; }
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

} // namespace ct::acq
