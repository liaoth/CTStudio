#pragma once

#include "AlarmAuditService.h"
#include "CalibrationCatalog.h"
#include "DeviceInterfaces.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace ct::acq {

struct HardwareSuite {
    IXRaySource *s600 = nullptr;
    IXRaySource *s300 = nullptr;
    IDetector *d4343 = nullptr;
    IDetector *dline = nullptr;
    IMotionController *motion = nullptr;
    ICollimator *collimator = nullptr;
    IFilterChanger *filter = nullptr;
    ISafetyMonitor *safety = nullptr;
};

// Section 5.1, 6.1, 7.1 & 7.2: Central Device Registry, Exclusive Resource
// Lease Guard, Safety Interlock Arbiter, and 7-Step Pair Switching Coordinator.
struct EmergencyStopSummary {
    CommandResult overall = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "SYSTEM", "emergencyStopAll",
                        "急停状态尚未确认", 999, true));
    CommandResult beamOffResult = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "ALL_SOURCES", "emergencyStopAll",
                        "射线源关束状态尚未确认", 903, true));
    CommandResult motionStopResult = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "MOTION", "emergencyStopAll",
                        "运动轴停止状态尚未确认", 904, true));
    CommandResult detectorStopResult = CommandResult::failed(
        ErrorInfo::make(ErrorCategory::Unknown, "DETECTORS", "emergencyStopAll",
                        "探测器停止状态尚未确认", 905, true));
    bool ok() const noexcept { return overall.ok(); }
};

class DeviceManager final {
public:
    DeviceManager(HardwareSuite suite,
                  CalibrationCatalog &catalog,
                  AlarmAuditService &alarms);
    ~DeviceManager();

    CommandResult connectAll();
    CommandResult connectSimulatedDevices();
    void disconnectAll();

    // Individual source lifecycle, advanced control, maintenance & manual emission
    CommandResult connectSource(SourceId id);
    CommandResult disconnectSource(SourceId id);
    CommandResult querySource(SourceId id);
    CommandResult setSourceParametersAdvanced(SourceId id,
                                              double kv,
                                              double microAmp,
                                              std::optional<double> targetPowerWatts,
                                              SourceOutControlMode controlMode);
    CommandResult runSourceMaintenanceWithOptions(SourceId id,
                                                  SourceMaintenanceKind kind,
                                                  std::optional<double> limitedKv);
    CommandResult cancelSourceMaintenance(SourceId id);
    CommandResult manualSourceXRayOn(SourceId id);
    CommandResult manualSourceXRayOff(SourceId id);

    // Individual detector lifecycle, configuration, calibration & template management
    CommandResult connectDetector(DetectorId id);
    CommandResult disconnectDetector(DetectorId id);
    CommandResult queryDetector(DetectorId id);
    CommandResult configureDetector(DetectorId id, const DetectorConfigureParams &params);
    CommandResult setDetectorCorrections(DetectorId id, bool offset, bool gain, bool defect);
    CommandResult startDetectorCalibration(DetectorId id, bool gainCalibration, int frameCount);
    CommandResult confirmDetectorCalibrationXRay(DetectorId id, bool xrayOn);
    CommandResult cancelDetectorCalibration(DetectorId id);
    // B3 / C2: Unified automated calibration workflow (Offset / Gain / Defect) owned by DeviceManager
    // so UI panels do not duplicate state machines, polling loops, or X-ray handshakes.
    CommandResult runAutoDetectorCalibration(DetectorId id,
                                             bool doOffset,
                                             bool doGain,
                                             bool doDefect,
                                             int frameCount = 8,
                                             const std::function<bool()> &isCanceled = {});
    void syncDetectorCalibrationLease(DetectorId id);
    CommandResult exportDetectorTemplate(DetectorId id,
                                         DetectorTemplateKind kind,
                                         const std::filesystem::path &packageDir);
    CommandResult importDetectorTemplate(DetectorId id,
                                         DetectorTemplateKind kind,
                                         const std::filesystem::path &packageDir);
    CommandResult saveDetectorImageProfile(const std::string &key,
                                           const DetectorImageProfile &profile);
    CommandResult checkEngineerAccess(const char *device, const char *operation);

    SystemState systemState() const;
    PairId activePair() const;
    std::optional<PairId> pendingSwitchTarget() const;
    std::uint64_t pairGeneration() const;
    std::uint64_t switchGeneration() const;
    std::uint64_t currentAcquisitionEpoch() const;
    std::uint64_t allocateNextAcquisitionEpoch();
    std::uint64_t nextCommandId();

    UserRole currentRole() const;
    std::string currentUserId() const;
    bool isSessionLocked() const;
    void setCurrentRole(UserRole role);
    void setActiveUser(const std::string &userId, UserRole role, bool sessionLocked = false);

    IXRaySource *source(SourceId id) const;
    IDetector *detector(DetectorId id) const;
    IXRaySource *activeSource() const;
    IXRaySource *inactiveSource() const;
    IDetector *activeDetector() const;
    IMotionController *motion() const;
    ICollimator *collimator() const;
    IFilterChanger *filterChanger() const;
    ISafetyMonitor *safetyMonitor() const;

    // External pure-C-ABI detector plugin adapters (obey runtime safety & interlock gates)
    CommandResult registerPluginDetector(std::string pluginId,
                                         std::shared_ptr<IDetector> detector);
    void unregisterPluginDetector(const std::string &pluginId);
    std::shared_ptr<IDetector> pluginDetector(const std::string &pluginId) const;
    std::vector<std::string> pluginDetectorIds() const;
    CommandResult acquirePluginDetectorFrame(const std::string &pluginId,
                                             std::chrono::milliseconds timeout,
                                             ImageFrame *outFrame);

    // Exclusive Lease Management (REQ-01 / T02)
    CommandResult acquireLease(const std::string &ownerId,
                               SystemState targetState,
                               bool allowXRay,
                               bool allowDetector,
                               bool allowMotion,
                               DeviceLease *outLease);
    void releaseLease(std::uint64_t leaseId, SystemState nextState = SystemState::Idle);
    std::optional<DeviceLease> activeLease() const;
    // Verify that `lease` still owns the active hardware slot with matching pair/switch
    // generations and that the system is not Switching, FaultLocked, or shutting down.
    ErrorInfo verifyLeaseActive(const DeviceLease &lease, bool requireXRay = false) const;

    // Authorized manual operations (enforcing active pair & lease rules!)
    CommandResult setSourceParameters(SourceId id, double kv, double microAmp);
    CommandResult selectS600Focus(FocalSpot spot);
    CommandResult setCollimatorAperture(double horizMm, double vertMm);
    CommandResult selectS300FilterSlot(int slotIndex);
    CommandResult runSourceMaintenance(SourceId id, SourceMaintenanceKind kind);
    CommandResult manualXRayOffAll();
    CommandResult emergencyStopAll(const std::string &reason);
    EmergencyStopSummary emergencyStopAllDetailed(const std::string &reason);

    // Manual motion operations (permitted when Idle OR during non-motion acquisition such as Live/DR)
    bool canManualMotionOperate() const;
    CommandResult moveAxisAbsolute(AxisId axis, double targetPos, double speed);
    CommandResult moveAxisRelative(AxisId axis, double delta, double speed);
    CommandResult moveTrModulo(double angleDeg, double speed);
    CommandResult initializeCtPosition();
    CommandResult connectMotionOnly();
    CommandResult disconnectMotionOnly();
    CommandResult resetMotionFaults();
    CommandResult setManualSzDzCoupling(bool enabled, std::uint64_t confirmExistingEpoch = 0);
    CommandResult jogAxisStart(AxisId axis, int dir, double speed,
                              std::function<bool()> isCanceled = {});
    CommandResult jogAxisStop(AxisId axis);
    void renewJogIntent(AxisId axis);
    CommandResult homeAxis(AxisId axis);
    CommandResult stopAllMotion();

    // Section 7.2: 7-Step Transactional Pair Switch (REQ-03 / T03 / T04 / T05)
    CommandResult requestSwitchPair(
        PairId targetPair,
        bool confirmAbortRunningTask,
        const std::function<void(const std::string &reason)> &abortRunningTaskHook = {});

    // Hardware Fault Reset & FaultLocked explicit recovery (Section 7.1 / T04 / T21)
    CommandResult resetDeviceFaultsAndRecover();

    // Pure read-only safety & health evaluation (no state mutation, safe for UI/preflight)
    ErrorInfo evaluateRuntimeSafetyGate(std::chrono::milliseconds maxStaleAge =
                                            std::chrono::milliseconds(5000)) const;

    // Active safety check: evaluates gate and enforces emergencyStopAll on active hazard
    ErrorInfo checkRuntimeSafetyGate(std::chrono::milliseconds maxStaleAge =
                                         std::chrono::milliseconds(5000));

    void setEmergencyAbortHook(std::function<void(const ErrorInfo &)> hook);
    void setAbortActiveRunHook(std::function<void(const std::string &)> hook);
    void setSwitchDelayForTestMs(int delayMs);
    void setEmergencyStopAfterLatchHookForTest(std::function<void()> hook);
    void setResetBeforeWaitHookForTest(std::function<void()> hook);
    void setResetBeforeCommitHookForTest(std::function<void()> hook);
    void forceSystemStateForCoordinator(SystemState state, std::uint64_t leaseId = 0);
    // P0-4: Shutdown gate blocks any new hazardous leases/beam/motion starts during application exit.
    void setShutdownGate(bool active) noexcept;
    bool isShutdownGateActive() const noexcept;

private:
    ErrorInfo evaluateRuntimeSafetyGateScoped(std::chrono::milliseconds maxStaleAge,
                                              bool requireSource,
                                              bool requireDetector,
                                              bool allowXRay) const;
    ErrorInfo checkRuntimeSafetyGateScoped(std::chrono::milliseconds maxStaleAge,
                                           bool requireSource,
                                           bool requireDetector,
                                           bool allowXRay);
    ErrorInfo verifyLeaseActiveLocked(const DeviceLease &lease, bool requireXRay) const;
    void pollWatchdogSafetyGate();

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
