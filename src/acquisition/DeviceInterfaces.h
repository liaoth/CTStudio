#pragma once

#include "DomainTypes.h"

#include <filesystem>
#include <future>
#include <functional>

namespace ct::acq {

// ---------------------------------------------------------------------------
// Section 6.2: Vendor-Independent Hardware & Subsystem Contracts
// All implementations own or delegate to dedicated worker threads; callers
// never block the GUI thread on vendor SDK or hardware I/O.
// ---------------------------------------------------------------------------

class IXRaySource {
public:
    virtual ~IXRaySource() = default;

    virtual SourceId sourceId() const noexcept = 0;
    virtual SourceSnapshot snapshot() const = 0;

    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;

    virtual CommandResult configure(double kv, double microAmp,
                                    const CommandRequest &req) = 0;
    virtual CommandResult selectFocus(FocalSpot spot,
                                      const CommandRequest &req) = 0;
    virtual CommandResult prepare(const CommandRequest &req) = 0;
    virtual CommandResult runMaintenance(SourceMaintenanceKind kind,
                                         const CommandRequest &req) = 0;

    virtual CommandResult requestXRayOn(const CommandRequest &req) = 0;
    // Emergency / safety stop and X-Ray OFF are always reachable even without
    // an active acquisition lease.
    virtual CommandResult requestXRayOff(std::uint64_t commandId = 0) = 0;
    virtual std::future<CommandResult> beginXRayOff(std::uint64_t commandId) {
        return std::async(std::launch::async, [this, commandId]{ return requestXRayOff(commandId); });
    }
    virtual CommandResult resetFault(const CommandRequest &req) = 0;

    virtual CommandResult query() {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(sourceId()), "query",
            "当前射线源后端不支持主动刷新硬件查询"));
    }
    virtual CommandResult configureAdvanced(double kv, double microAmp,
                                            std::optional<double> targetPowerWatts,
                                            SourceOutControlMode controlMode,
                                            const CommandRequest &req) {
        (void)targetPowerWatts;
        (void)controlMode;
        return configure(kv, microAmp, req);
    }
    virtual CommandResult runMaintenanceWithOptions(SourceMaintenanceKind kind,
                                                    std::optional<double> limitedKv,
                                                    const CommandRequest &req) {
        (void)limitedKv;
        return runMaintenance(kind, req);
    }
    virtual CommandResult cancelMaintenance(std::uint64_t commandId = 0) {
        return requestXRayOff(commandId);
    }

    // Optional synchronous admission boundary installed by DeviceManager.
    // The executor acquires the same synchronization boundary as lease revocation,
    // verifies that `lease` still owns the active slot with matching pair/switch
    // generations, invokes `submitNonBlocking` ONLY while valid (pure non-blocking
    // queue submission, ZERO device I/O), and releases the lock BEFORE device I/O wait.
    using BeamAdmissionExecutor =
        std::function<ErrorInfo(const DeviceLease &lease,
                                const std::function<void()> &submitNonBlocking)>;
    virtual void setBeamAdmissionExecutor(BeamAdmissionExecutor /*executor*/) {}
};

class IDetector {
public:
    virtual ~IDetector() = default;

    virtual DetectorId detectorId() const noexcept = 0;
    virtual DetectorSnapshot snapshot() const = 0;

    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;

    virtual CommandResult configure(const DetectorConfigureParams &params,
                                    const CommandRequest &req) = 0;
    virtual CommandResult prepare(const CommandRequest &req) = 0;
    virtual CommandResult start(std::uint64_t acquisitionEpoch,
                                const CommandRequest &req) = 0;
    virtual CommandResult softwareTrigger(const CommandRequest &req) = 0;
    // Emit a hardware-synchronized trigger pulse (used by encoder trigger bus).
    virtual CommandResult onHardwareTrigger(std::uint64_t triggerId,
                                            double encoderAngleDeg,
                                            double szMm,
                                            double dzMm) = 0;
    virtual std::uint64_t setLiveRecording(std::uint64_t, bool) { return 0; }
    virtual CommandResult stop(std::uint64_t commandId = 0) = 0;

    // Non-blocking / bounded wait data consumption for DataPipeline workers.
    virtual std::optional<ImageFrame> pollFrame(std::chrono::milliseconds timeout) = 0;
    virtual std::optional<LineBlock> pollLineBlock(std::chrono::milliseconds timeout) = 0;

    virtual CommandResult runInternalCalibration(bool gainCalibration,
                                                 int frameCount,
                                                 const CommandRequest &req) = 0;
    virtual CommandResult confirmCalibrationXRay(bool xrayOn) = 0;

    virtual CommandResult query() {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(detectorId()), "query",
            "当前探测器后端不支持主动刷新硬件查询"));
    }
    virtual CommandResult setCorrections(bool, bool, bool, const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(detectorId()), "setCorrections",
            "当前探测器后端不支持独立设置硬件校正开关"), req.commandId);
    }
    virtual CommandResult cancelCalibration() {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(detectorId()), "cancelCalibration",
            "当前探测器后端不支持取消校准"));
    }
    virtual CommandResult exportCalibrationTemplate(DetectorTemplateKind,
                                                    const std::filesystem::path &,
                                                    const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(detectorId()), "exportCalibrationTemplate",
            "当前探测器后端不支持导出校准模板"), req.commandId);
    }
    virtual CommandResult importCalibrationTemplate(DetectorTemplateKind,
                                                    const std::filesystem::path &,
                                                    const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, toString(detectorId()), "importCalibrationTemplate",
            "当前探测器后端不支持导入校准模板"), req.commandId);
    }
    virtual bool saveImageProfile(const std::string &, const DetectorImageProfile &) {
        return false;
    }
    virtual std::optional<DetectorImageMap> resolveImageMap(int width, int height) const {
        (void)width;
        (void)height;
        return std::nullopt;
    }
};

using HardwareTriggerCallback = std::function<void(
    std::uint64_t triggerId, double actualAngleDeg, double szMm, double dzMm)>;

class IMotionController {
public:
    virtual ~IMotionController() = default;

    virtual MotionSnapshot snapshot() const = 0;
    virtual AxisConfig axisConfig(AxisId id) const = 0;
    virtual CommandResult setAxisConfig(const AxisConfig &cfg) = 0;

    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;

    virtual CommandResult setAxisEnabled(AxisId axis, bool enabled,
                                         const CommandRequest &req) = 0;
    virtual CommandResult homeAxis(AxisId axis, const CommandRequest &req) = 0;
    virtual CommandResult jogStart(AxisId axis, int direction, double speed,
                                   const CommandRequest &req) = 0;
    virtual CommandResult jogStop(AxisId axis) = 0;
    virtual void renewJogIntent(AxisId) {}
    virtual CommandResult moveAbsolute(AxisId axis, double targetPos,
                                       double speed,
                                       const CommandRequest &req) = 0;
    virtual CommandResult moveRelative(AxisId axis, double delta,
                                       double speed,
                                       const CommandRequest &req) = 0;
    // Manual single-turn target; accumulated scan coordinates remain unchanged.
    virtual CommandResult moveTrModulo(double, double, const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported,"TR","moveTrModulo",
            "当前后端未提供 TR 单圈定位"),req.commandId);
    }
    virtual CommandResult moveAxesSimultaneous(
        const std::vector<std::pair<AxisId, double>> &, double,
        const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "MOTION", "moveAxesSimultaneous",
            "当前后端不支持多轴并发定位"), req.commandId);
    }

    // Nonblocking start. Completion, cancellation and faults are observed through
    // snapshot()/stopAll(). Never substitute two serialized position commands.
    virtual CommandResult startFreeRunningMove(const FreeRunningMove &, const CommandRequest &req) {
        return CommandResult::rejected(ErrorInfo::make(ErrorCategory::CapabilityUnsupported,
            "MOTION","startFreeRunningMove","Bounded free-running motion is unavailable"),req.commandId);
    }

    // Coordinated SZ/DZ trajectory for Line DR (Section 3.3 & 8.3)
    virtual CommandResult prepareSzDzTrajectory(const SzDzLinkageTrajectory &traj,
                                                const CommandRequest &req) = 0;
    virtual CommandResult startSzDzTrajectory(HardwareTriggerCallback onLineTrigger,
                                              const CommandRequest &req) = 0;

    // Hardware encoder trigger plan on TR for Continuous CT (Section 8.5)
    virtual CommandResult prepareTrContinuousScan(const TrContinuousTriggerPlan &plan,
                                                  const CommandRequest &req) = 0;
    virtual CommandResult startTrContinuousScan(HardwareTriggerCallback onAngleTrigger,
                                                const CommandRequest &req) = 0;

    // Stop is always reachable without lease barriers.
    virtual CommandResult stopAll(bool emergency = false) = 0;
    virtual CommandResult resetFault(const CommandRequest &req) = 0;
    virtual CommandResult setManualSzDzCoupling(bool, const CommandRequest &req, std::uint64_t = 0) {
        return CommandResult::rejected(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "MOTION", "setManualSzDzCoupling",
            "当前后端不支持手动电子齿轮耦合"), req.commandId);
    }
};

class ICollimator {
public:
    virtual ~ICollimator() = default;

    virtual CollimatorSnapshot snapshot() const = 0;
    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;
    virtual CommandResult setAperture(double horizontalMm, double verticalMm,
                                      const CommandRequest &req) = 0;
    virtual CommandResult stop() = 0;
    virtual CommandResult resetFault(const CommandRequest &req) = 0;
};

class IFilterChanger {
public:
    virtual ~IFilterChanger() = default;

    virtual FilterSnapshot snapshot() const = 0;
    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;
    virtual CommandResult selectSlot(int slotIndex,
                                     const CommandRequest &req) = 0;
    virtual CommandResult resetFault(const CommandRequest &req) = 0;
};

using InterlockEventCallback = std::function<void(const InterlockSnapshot &)>;

class ISafetyMonitor {
public:
    virtual ~ISafetyMonitor() = default;

    virtual InterlockSnapshot snapshot() const = 0;
    virtual CommandResult connect() = 0;
    virtual CommandResult disconnect() = 0;
    // Replace/clear outside the snapshot lock and wait for prior in-flight calls
    // before returning (excluding its own frame when unsubscribing itself).
    virtual void setEventCallback(InterlockEventCallback callback) = 0;
};

} // namespace ct::acq
