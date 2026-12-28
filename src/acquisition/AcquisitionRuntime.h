#pragma once

#include "AcquisitionService.h"
#include "AlarmAuditService.h"
#include "CalibrationCatalog.h"
#include "DeviceManager.h"
#include "VarexD4343Adapter.h"
#include "DetectorDirectSession.h"
#include "../security/UserAuthService.h"

#include "../../devices/dline/DLineDetector.h"
#include "../../devices/motion/MotionAndAuxAdapters.h"
#include "../../devices/s300_xcom/S300XComSource.h"
#include "../../devices/s600/S600Source.h"
#include "../../devices/safety_io/SafetyMonitor.h"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

struct PluginPolicyOptions {
    bool enforceAllowlist = false;
    bool requireSha256 = false;
    std::vector<std::string> allowedIds;
    std::vector<std::filesystem::path> directories;
};

struct RuntimeOptions {
    bool useRealHardware = false;
    std::filesystem::path projectRoot;
    int simulatedMotionStepMs = 4;
    int simulatedSourceSettleMs = 8;

    // Optional per-device deployment overrides (from hardware.json or CLI).
    std::optional<bool> s300UseRealCom;
    S300XComOptions s300Options;

    std::optional<bool> d4343UseRealHardware;
    D4343AdapterOptions d4343Options;
    std::optional<OpcUaMotionOptions> motionOpcUa;

    std::vector<FlightCalibration> flightCalibrations;
    PluginPolicyOptions plugins;

    std::filesystem::path authStorePath;
    std::filesystem::path hardwareConfigPath;
    std::function<std::int64_t()> authClockMsFn;
};

// Loads versioned JSON hardware deployment config (formatVersion == 1).
// Leaves outOptions untouched on any parse/schema/version error.
CommandResult loadHardwareConfigFile(const std::filesystem::path &path,
                                     RuntimeOptions &outOptions);
CommandResult saveD4343HardwareConfigFile(const std::filesystem::path &path,
                                          const D4343AdapterOptions &options);
CommandResult saveS300HardwareConfigFile(const std::filesystem::path &path,
                                         const S300XComOptions &options);
CommandResult saveMotionHardwareConfigFile(const std::filesystem::path &path,
                                           const std::optional<OpcUaMotionOptions> &options);

// Owns the full non-singleton industrial acquisition stack for constructor
// injection into UI modules and integration tests (Section 5.1).
class AcquisitionRuntime final {
public:
    explicit AcquisitionRuntime(RuntimeOptions options = {});
    ~AcquisitionRuntime();

    S600Source &s600() { return *s600_; }
    S300XComSource &s300() { return *s300_; }
    VarexD4343Adapter &d4343() { return *d4343_; }
    DLineDetector &dline() { return *dline_; }
    MotionControllerAdapter &motionAdapter() { return *motion_; }
    CollimatorAdapter &collimatorAdapter() { return *collimator_; }
    FilterChangerAdapter &filterAdapter() { return *filter_; }
    SafetyMonitorAdapter &safetyAdapter() { return *safety_; }

    CalibrationCatalog &catalog() { return catalog_; }
    AlarmAuditService &alarms() { return alarms_; }
    DeviceManager &devices() { return *deviceManager_; }
    AcquisitionService &acquisition() { return *acquisitionService_; }
    DetectorDirectSession &detectorDirect() { return *detectorDirect_; }
    security::UserAuthService &auth() { return *auth_; }

    CommandResult reconfigureD4343(const D4343AdapterOptions &options,
                                   bool persistToHardwareConfig);
    CommandResult reconfigureS300(const S300XComOptions &options,
                                  bool persistToHardwareConfig);
    CommandResult reconfigureMotionOpcUa(const std::optional<OpcUaMotionOptions> &options,
                                         bool persistToHardwareConfig);
    bool d4343StartupAutoConnect() const noexcept { return d4343StartupAutoConnect_; }
    bool s300StartupAutoConnect() const noexcept { return s300StartupAutoConnect_; }
    bool motionStartupAutoConnect() const noexcept { return motionStartupAutoConnect_; }
    std::filesystem::path hardwareConfigPath() const { return hardwareConfigPath_; }
    std::filesystem::path defaultWorkBaseRoot() const { return workBaseRoot_; }

private:
    std::filesystem::path hardwareConfigPath_;
    std::filesystem::path workBaseRoot_;
    bool d4343StartupAutoConnect_ = false;
    bool s300StartupAutoConnect_ = false;
    bool motionStartupAutoConnect_ = false;
    CalibrationCatalog catalog_;
    AlarmAuditService alarms_;
    std::unique_ptr<SafetyMonitorAdapter> safety_;
    std::unique_ptr<S600Source> s600_;
    std::unique_ptr<S300XComSource> s300_;
    std::unique_ptr<VarexD4343Adapter> d4343_;
    std::unique_ptr<DLineDetector> dline_;
    std::unique_ptr<MotionControllerAdapter> motion_;
    std::unique_ptr<CollimatorAdapter> collimator_;
    std::unique_ptr<FilterChangerAdapter> filter_;
    std::unique_ptr<DeviceManager> deviceManager_;
    std::unique_ptr<AcquisitionService> acquisitionService_;
    std::unique_ptr<DetectorDirectSession> detectorDirect_;
    std::unique_ptr<security::UserAuthService> auth_;
};

} // namespace ct::acq
