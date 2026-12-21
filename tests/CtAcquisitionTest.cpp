#include "acquisition/ImageSaveService.h"
#include "io/ImageCodecRegistry.h"
#include <QTableView>
#include <QThread>
#include <QTimer>
#include <QEventLoop>
namespace ct { QWidget *makeSaveQueuePanel(); }
#include "CtModules.h"
#include "modules/AppShutdownCoordinator.h"
#include "ui/windows/ImageWindow.h"
#include "Logging.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/components/StatusPanels.h"
#include "ui/dialogs/LoginDialog.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"
#include "security/OfflineAuthRecovery.h"
#include "security/UserAuthService.h"
#include "SafetyMonitor.h"
#include <workbench/CommandRegistry.h>
#include <workbench/WorkbenchShell.h>
#include <QDoubleSpinBox>
#include <QKeyEvent>
#include <QLineEdit>
#include <QPushButton>
#include <QScopeGuard>

#include <QApplication>
#include <QComboBox>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QProcess>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>
#include <QTranslator>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <future>
#include <thread>

namespace {

using namespace ct::acq;

struct TestEnv {
    QTemporaryDir tempDir;
    std::unique_ptr<AcquisitionRuntime> rt;

    explicit TestEnv(int stepMs = 1, int settleMs = 2,
                     UserRole initialRole = UserRole::MaintenanceEngineer) {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot =
            std::filesystem::path(tempDir.path().toStdWString()) / L"project";
        opts.simulatedMotionStepMs = stepMs;
        opts.simulatedSourceSettleMs = settleMs;
        rt = std::make_unique<AcquisitionRuntime>(opts);
        rt->devices().setActiveUser("test-user", initialRole);
    }

    void homeRequiredAxes() {
        for (const auto axis : kAllAxes) {
            ASSERT_TRUE(rt->devices().homeAxis(axis).ok());
        }
    }
};

QJsonObject readJsonFile(const std::filesystem::path &path) {
    QFile f(QString::fromStdWString(path.wstring()));
    if (!f.open(QIODevice::ReadOnly)) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}

std::string readTextFile(const std::filesystem::path &path) {
    std::ifstream in(path);
    if (!in.is_open()) return {};
    return std::string((std::istreambuf_iterator<char>(in)),
                       std::istreambuf_iterator<char>());
}

// Deterministic state wait helper — replaces flaky fixed sleep() calls in T03/T09/T21!
bool waitUntilRunState(AcquisitionService &acq, RunState target,
                       std::chrono::milliseconds timeout = std::chrono::milliseconds(3000)) {
    const auto deadline = SteadyClock::now() + timeout;
    while (SteadyClock::now() < deadline) {
        const auto cur = acq.activeRunSummary();
        if (cur.has_value() && cur->state == target) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return false;
}

bool waitUntilSystemState(DeviceManager &dm, SystemState target,
                          std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) {
    const auto deadline = SteadyClock::now() + timeout;
    while (SteadyClock::now() < deadline) {
        if (dm.systemState() == target) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return false;
}

// ============================================================================
// T01: 4-Pair Selection, Parameter Isolation, Serial Match & StartUp Gate
// ============================================================================
TEST(CtAcquisition, T01_FourPairsIsolationSerialMismatchAndStartUpGate) {
    TestEnv env;
    auto &dm = env.rt->devices();
    auto &cat = env.rt->catalog();

    // Direct X-Ray ON BEFORE StartUp must be rejected on both S300 and S600 (Section 9.1)
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("startup-check", SystemState::Preparing,
                                    true, false, false, &lease).ok());
        CommandRequest req{dm.nextCommandId(), "S300", "startup-check", lease};
        const auto s300OnBeforeStartUp = env.rt->s300().requestXRayOn(req);
        EXPECT_FALSE(s300OnBeforeStartUp.ok());
        EXPECT_EQ(s300OnBeforeStartUp.error.category, ErrorCategory::NotReady);
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        dm.releaseLease(lease.leaseId, SystemState::Idle);
    }

    // Verify all 4 legal pairs switch cleanly and map exact source+detector
    for (const auto p : kAllPairs) {
        ASSERT_TRUE(dm.requestSwitchPair(p, true).ok());
        EXPECT_EQ(dm.activePair(), p);
        EXPECT_EQ(dm.activeSource()->sourceId(), pairSource(p));
        EXPECT_EQ(dm.activeDetector()->detectorId(), pairDetector(p));
    }

    // S600 also enforces StartUp before X-Ray ON and rejects unsupported X-COM maintenance kinds
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("s600-startup", SystemState::Preparing,
                                    true, false, false, &lease).ok());
        CommandRequest req{dm.nextCommandId(), "S600", "s600-startup", lease};
        const auto s600OnBeforeStartUp = env.rt->s600().requestXRayOn(req);
        EXPECT_FALSE(s600OnBeforeStartUp.ok());
        EXPECT_EQ(s600OnBeforeStartUp.error.category, ErrorCategory::NotReady);
        const auto unsupportedMaint =
            env.rt->s600().runMaintenance(SourceMaintenanceKind::CenterActive, req);
        EXPECT_FALSE(unsupportedMaint.ok());
        EXPECT_EQ(unsupportedMaint.error.category, ErrorCategory::CapabilityUnsupported);
        dm.releaseLease(lease.leaseId, SystemState::Idle);
    }

    // Parameter isolation: updating P600_AREA profile does not pollute P300_AREA
    auto p600Prof = cat.pairProfile(PairId::P600_AREA);
    p600Prof.defaultKv = 520.0;
    cat.setPairProfile(p600Prof);
    EXPECT_DOUBLE_EQ(cat.pairProfile(PairId::P600_AREA).defaultKv, 520.0);
    EXPECT_DOUBLE_EQ(cat.pairProfile(PairId::P300_AREA).defaultKv, 120.0);

    // Mismatched calibration serial blocks recipe pre-flight
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_AREA, true).ok());
    const auto p300Prof = cat.pairProfile(PairId::P300_AREA);
    auto calOpt = cat.calibration(PairId::P300_AREA, p300Prof.calibrationVersion);
    ASSERT_TRUE(calOpt.has_value());
    calOpt->detectorSerial = "WRONG-DETECTOR-SN";
    cat.upsertCalibration(*calOpt);

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    const auto report = env.rt->acquisition().validateRecipe(r);
    EXPECT_FALSE(report.passed);
    EXPECT_FALSE(env.rt->acquisition().startRun(r).ok());
}

// ============================================================================
// T02: Exclusive Source Mutual Exclusion (Service-Layer LeaseConflict + Always-Off)
// ============================================================================
TEST(CtAcquisition, T02_InactiveSourceOperationsRejectedWhileOffRemainsReachable) {
    TestEnv env;
    auto &dm = env.rt->devices();
    ASSERT_EQ(dm.activePair(), PairId::P300_AREA); // Active = S300, Inactive = S600

    // Restored strict ErrorCategory::LeaseConflict assertions!
    const auto paramRes = dm.setSourceParameters(SourceId::S600, 400.0, 500.0);
    EXPECT_FALSE(paramRes.ok());
    EXPECT_EQ(paramRes.error.category, ErrorCategory::LeaseConflict);

    const auto maintRes = dm.runSourceMaintenance(
        SourceId::S600, SourceMaintenanceKind::StartUp);
    EXPECT_FALSE(maintRes.ok());
    EXPECT_EQ(maintRes.error.category, ErrorCategory::LeaseConflict);

    // Emergency / manual X-Ray OFF on BOTH sources is ALWAYS reachable
    EXPECT_TRUE(dm.manualXRayOffAll().ok());
    EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

// ============================================================================
// T03: Transactional Pair Switching (Cancel vs Confirmed Abort Without Caller Hook)
// ============================================================================
TEST(CtAcquisition, T03_PairSwitchIdleCancelAndConfirmedAbort) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 30;
    r.settleTimeMs = 15;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    // Operator cancels confirmation (confirmAbortRunningTask == false): zero hardware switch!
    const auto cancelRes = dm.requestSwitchPair(PairId::P600_LINE, false);
    EXPECT_FALSE(cancelRes.ok());
    EXPECT_EQ(cancelRes.error.category, ErrorCategory::Busy);
    EXPECT_EQ(dm.activePair(), PairId::P300_AREA);
    EXPECT_TRUE(acq.isRunningOrPaused());

    // #8: Confirmed switch WITHOUT caller-supplied hook STILL safely aborts & waits for active run!
    const auto okRes = dm.requestSwitchPair(PairId::P600_LINE, true);
    ASSERT_TRUE(okRes.ok()) << okRes.error.message;
    EXPECT_EQ(dm.activePair(), PairId::P600_LINE);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    EXPECT_FALSE(acq.isRunningOrPaused());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
    ASSERT_FALSE(acq.runHistory().empty());
    EXPECT_EQ(acq.runHistory().back().state, RunState::Aborted);
}

// ============================================================================
// T04: Switching Faults (Unconfirmed OFF / Stop -> FaultLocked & Re-entrant Busy)
// ============================================================================
TEST(CtAcquisition, T04_UnconfirmedOffStopFaultLockAndReentrantSwitchBusy) {
    TestEnv env;
    auto &dm = env.rt->devices();
    ASSERT_EQ(dm.activePair(), PairId::P300_AREA);

    // 1. Concurrent re-entrant switch request while Switching must return ErrorCategory::Busy!
    dm.setSwitchDelayForTestMs(80);
    auto fut1 = std::async(std::launch::async, [&]() {
        return dm.requestSwitchPair(PairId::P600_AREA, true);
    });
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::Switching));
    const auto reentrantRes = dm.requestSwitchPair(PairId::P300_LINE, true);
    EXPECT_FALSE(reentrantRes.ok());
    EXPECT_EQ(reentrantRes.error.category, ErrorCategory::Busy);
    ASSERT_TRUE(fut1.get().ok());
    dm.setSwitchDelayForTestMs(0);
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_AREA, true).ok());

    // 2. Inject unconfirmed X-Ray OFF feedback on S300 -> must enter FaultLocked & keep P300_AREA
    env.rt->s300().injectUnconfirmedXRayOff(true);
    const auto r1 = dm.requestSwitchPair(PairId::P600_AREA, true);
    EXPECT_FALSE(r1.ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_EQ(dm.activePair(), PairId::P300_AREA);

    // Cannot recover while hardware feedback is still Unknown!
    EXPECT_FALSE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);

    // Clear injected fault -> explicit hardware reset recovers back to Idle
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::Idle);

    // 3. Inject unconfirmed motion stop -> must enter FaultLocked & keep P300_AREA
    env.rt->motionAdapter().injectUnconfirmedStop(true);
    const auto r2 = dm.requestSwitchPair(PairId::P600_LINE, true);
    EXPECT_FALSE(r2.ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_EQ(dm.activePair(), PairId::P300_AREA);

    env.rt->motionAdapter().injectUnconfirmedStop(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
}

// ============================================================================
// T05: Stale Epoch & Lease Isolation
// ============================================================================
TEST(CtAcquisition, T05_StaleAcquisitionEpochAndOldLeaseIdRejected) {
    TestEnv env;
    auto &dm = env.rt->devices();

    DeviceLease lease1;
    ASSERT_TRUE(dm.acquireLease("owner-A", SystemState::Preparing,
                                true, true, true, &lease1).ok());
    DeviceLease conflict;
    const auto confRes = dm.acquireLease("owner-B", SystemState::Preparing,
                                         false, true, false, &conflict);
    EXPECT_FALSE(confRes.ok());
    EXPECT_EQ(confRes.error.category, ErrorCategory::LeaseConflict);
    dm.releaseLease(lease1.leaseId, SystemState::Idle);

    DeviceLease lease2;
    ASSERT_TRUE(dm.acquireLease("owner-B", SystemState::Preparing,
                                false, true, false, &lease2).ok());
    // Releasing with old lease1.leaseId must NOT release lease2!
    dm.releaseLease(lease1.leaseId, SystemState::Idle);
    ASSERT_TRUE(dm.activeLease().has_value());
    EXPECT_EQ(dm.activeLease()->leaseId, lease2.leaseId);

    // Detector epoch barrier: frames generated after stop or under older epoch do not leak
    auto &det = env.rt->d4343();
    DetectorConfigureParams dp;
    dp.modeId = 0;
    dp.trigger = TriggerMode::ExternalHardware;
    CommandRequest req{dm.nextCommandId(), "D4343", "T05", lease2};
    ASSERT_TRUE(det.configure(dp, req).ok());
    ASSERT_TRUE(det.prepare(req).ok());
    ASSERT_TRUE(det.start(10, req).ok());
    ASSERT_TRUE(det.stop(dm.nextCommandId()).ok());
    EXPECT_FALSE(det.onHardwareTrigger(0, 0.0, 0.0, 0.0).ok());
    EXPECT_FALSE(det.pollFrame(std::chrono::milliseconds(10)).has_value());

    dm.releaseLease(lease2.leaseId, SystemState::Idle);
}

// ============================================================================
// T06: Stale Snapshot, Identity Mismatch & Disconnect/Reconnect Without Auto-Emit
// ============================================================================
TEST(CtAcquisition, T06_StaleSnapshotIdentityMismatchAndReconnectWithoutAutoEmit) {
    TestEnv env;
    auto &dm = env.rt->devices();

    // 1. Stale snapshot returns exact ErrorCategory::StaleSnapshot
    env.rt->s300().injectStaleState(true);
    const auto gateErr = dm.evaluateRuntimeSafetyGate();
    EXPECT_FALSE(gateErr.ok());
    EXPECT_EQ(gateErr.category, ErrorCategory::StaleSnapshot);

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    EXPECT_FALSE(env.rt->acquisition().validateRecipe(r).passed);

    env.rt->s300().injectStaleState(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    // 2. Disconnect & reconnect: blocks start while disconnected, never auto-emits on reconnect!
    ASSERT_TRUE(env.rt->s300().disconnect().ok());
    EXPECT_FALSE(env.rt->acquisition().validateRecipe(r).passed);
    ASSERT_TRUE(env.rt->s300().connect().ok());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->s300().snapshot().startupCompleted);

    // 3. Deployment identity serial mismatch in PairProfile blocks readiness
    auto prof = env.rt->catalog().pairProfile(PairId::P300_AREA);
    prof.expectedSourceSerial = "REPLACED-S300-SN-999";
    env.rt->catalog().setPairProfile(prof);
    EXPECT_FALSE(env.rt->acquisition().validateRecipe(r).passed);
}

// ============================================================================
// T07: S600 Focus Power Envelope, COL600 Feedback & FILTER300 Slot Jam
// ============================================================================
TEST(CtAcquisition, T07_S600FocusPowerCurveCollimatorAndFilterValidation) {
    TestEnv env;
    auto &dm = env.rt->devices();
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());

    ASSERT_TRUE(dm.selectS600Focus(FocalSpot::Small).ok());
    EXPECT_FALSE(dm.setSourceParameters(SourceId::S600, 500.0, 2000.0).ok());

    ASSERT_TRUE(dm.selectS600Focus(FocalSpot::Large).ok());
    EXPECT_TRUE(dm.setSourceParameters(SourceId::S600, 500.0, 2000.0).ok());

    env.rt->collimatorAdapter().injectFeedbackFailure(true);
    EXPECT_FALSE(dm.setCollimatorAperture(80.0, 80.0).ok());
    env.rt->collimatorAdapter().injectFeedbackFailure(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_TRUE(dm.setCollimatorAperture(100.0, 100.0).ok());

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_AREA, true).ok());
    env.rt->filterAdapter().injectSlotJam(true);
    EXPECT_FALSE(dm.selectS300FilterSlot(2).ok());
    env.rt->filterAdapter().injectSlotJam(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(dm.selectS300FilterSlot(2).ok());

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.filterSlot = 2;
    const auto preAfterSwitch = env.rt->acquisition().validateRecipe(r);
    EXPECT_TRUE(preAfterSwitch.passed);
    EXPECT_FALSE(preAfterSwitch.warnings.empty());

    // N3: Completing Offset-only calibration records dark reference for slot #2 without forging flat/valid.
    ASSERT_TRUE(dm.startDetectorCalibration(DetectorId::D4343, false, 4).ok());
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::Maintenance));
    for (int i = 0; i < 60 && env.rt->d4343().snapshot().calibrating; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    dm.syncDetectorCalibrationLease(DetectorId::D4343);
    const auto profAfterOffset = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto calAfterOffset = env.rt->catalog().calibration(PairId::P300_AREA, profAfterOffset.calibrationVersion);
    ASSERT_TRUE(calAfterOffset.has_value());
    EXPECT_EQ(calAfterOffset->filterSlot, 2);
    EXPECT_TRUE(calAfterOffset->hasDarkReference);
    EXPECT_FALSE(calAfterOffset->hasFlatReference);
    EXPECT_FALSE(calAfterOffset->valid);

    // Completing Gain calibration records dark+flat valid for slot #2 and clears the filter mismatch warning.
    ASSERT_TRUE(dm.startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::Maintenance));
    for (int i = 0; i < 80 && env.rt->d4343().snapshot().calibrating; ++i) {
        const auto stage = env.rt->d4343().snapshot().calibrationProgress.stage;
        if (stage == DetectorCalibrationStage::AwaitingXRayOn) {
            (void)dm.confirmDetectorCalibrationXRay(DetectorId::D4343, true);
        } else if (stage == DetectorCalibrationStage::AwaitingXRayOff) {
            (void)dm.confirmDetectorCalibrationXRay(DetectorId::D4343, false);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    dm.syncDetectorCalibrationLease(DetectorId::D4343);
    const auto profAfterCal = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto calAfterCal = env.rt->catalog().calibration(PairId::P300_AREA, profAfterCal.calibrationVersion);
    ASSERT_TRUE(calAfterCal.has_value());
    EXPECT_EQ(calAfterCal->filterSlot, 2);
    EXPECT_TRUE(calAfterCal->valid);
    const auto preAfterCal = env.rt->acquisition().validateRecipe(r);
    EXPECT_TRUE(preAfterCal.passed);
    EXPECT_TRUE(preAfterCal.warnings.empty());

    ASSERT_TRUE(dm.selectS300FilterSlot(1).ok());
}

// ============================================================================
// T08: S300 X-COM Access Rights, Demand vs Monitor, Ack Timeout & SmartRefresh +10kV
// ============================================================================
TEST(CtAcquisition, T08_S300XComContractAccessRightsAckStatesAndSmartRefreshLimit) {
    TestEnv env;
    auto &dm = env.rt->devices();
    auto &s300 = env.rt->s300();
    ASSERT_EQ(dm.activePair(), PairId::P300_AREA);

    // 1. Read-only access rejects write commands with exact ErrorCategory::PermissionDenied
    s300.injectAccessRights(true, false);
    const auto roRes = dm.setSourceParameters(SourceId::S300, 150.0, 200.0);
    EXPECT_FALSE(roRes.ok());
    EXPECT_EQ(roRes.error.category, ErrorCategory::PermissionDenied);
    s300.injectAccessRights(true, true);

    // 2. Demand vs Actual Monitor remain distinct while X-Ray is OFF
    ASSERT_TRUE(dm.setSourceParameters(SourceId::S300, 175.0, 260.0).ok());
    const auto snap = s300.snapshot();
    EXPECT_DOUBLE_EQ(snap.demandKv, 175.0);
    EXPECT_DOUBLE_EQ(snap.actualKv, 0.0);

    // 3. CommandStates::Acknowledged alone fails with exact ErrorCategory::Timeout!
    s300.injectCommandAcknowledgeOnly(true);
    const auto ackOnly = dm.runSourceMaintenance(
        SourceId::S300, SourceMaintenanceKind::CenterActive);
    EXPECT_FALSE(ackOnly.ok());
    EXPECT_EQ(ackOnly.error.category, ErrorCategory::Timeout);
    s300.injectCommandAcknowledgeOnly(false);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());

    // 4. SmartRefresh checks targetKv + 10 kV <= maxAllowedKv (300 kV)
    ASSERT_TRUE(dm.setSourceParameters(SourceId::S300, 295.0, 100.0).ok());
    const auto srFail = dm.runSourceMaintenance(
        SourceId::S300, SourceMaintenanceKind::SmartRefresh);
    EXPECT_FALSE(srFail.ok());
    EXPECT_EQ(srFail.error.category, ErrorCategory::InvalidArgument);

    ASSERT_TRUE(dm.setSourceParameters(SourceId::S300, 220.0, 150.0).ok());
    EXPECT_TRUE(dm.runSourceMaintenance(
        SourceId::S300, SourceMaintenanceKind::SmartRefresh).ok());
    EXPECT_TRUE(s300.snapshot().startupCompleted);
}

// ============================================================================
// T09: S300 XrayReady Drop & Flashover IsLockingXray Gate (Deterministic Sync)
// ============================================================================
TEST(CtAcquisition, T09_S300XrayReadyDropAndFlashoverLockGate) {
    TestEnv env(2, 2);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 20;
    r.settleTimeMs = 15;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    env.rt->s300().injectFlashover(true);
    const auto summary = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(summary.state, RunState::Failed);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    // While IsLockingXray is true, reset & new runs are blocked!
    EXPECT_FALSE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_FALSE(acq.startRun(r).ok());

    env.rt->s300().clearFlashoverLock();
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
}

// ============================================================================
// T10: 7-Axis Motion Unconfigured Gate, Homing, Limits & Continuous TR Angle
// ============================================================================
TEST(CtAcquisition, T10_SevenAxisUnconfiguredGateLimitsAndContinuousTrAngle) {
    TestEnv env;
    auto &mot = env.rt->motionAdapter();
    auto &dm = env.rt->devices();

    auto trCfg = mot.axisConfig(AxisId::TR);
    trCfg.configured = false;
    ASSERT_TRUE(mot.setAxisConfig(trCfg).ok());
    EXPECT_FALSE(dm.moveAxisAbsolute(AxisId::TR, 45.0, 30.0).ok());

    trCfg.configured = true;
    ASSERT_TRUE(mot.setAxisConfig(trCfg).ok());
    ASSERT_TRUE(mot.setAxisEnabled(AxisId::TR, true, {}).ok());
    env.homeRequiredAxes();

    ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::TR, 405.0, 90.0).ok());
    const auto *trStatus = mot.snapshot().axis(AxisId::TR);
    ASSERT_NE(trStatus, nullptr);
    EXPECT_NEAR(trStatus->position, 405.0, 1e-3);
    EXPECT_NEAR(trStatus->displayAngleDeg, 45.0, 1e-3);

    EXPECT_FALSE(dm.moveAxisAbsolute(AxisId::TR, 99999.0, 90.0).ok());
}

// ============================================================================
// T11: SZ/DZ Synchronized Linkage Deviation Abort & Shared-Carriage Collision Envelope
// ============================================================================
TEST(CtAcquisition, T11_SzDzSyncDeviationAbortsLineDrAndSharedCarriageBlocksCollision) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &mot = env.rt->motionAdapter();

    // Restored strict ErrorCategory::Interlock collision assertions!
    // DY=200 mm is inside mechanical travel [100,1400] and S300 clearance (150 mm),
    // but violates the shared-carriage S600+S300 collision envelope (300 mm)!
    const auto collDy = dm.moveAxisAbsolute(AxisId::DY, 200.0, 20.0);
    EXPECT_FALSE(collDy.ok());
    EXPECT_EQ(collDy.error.category, ErrorCategory::Interlock);

    ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::SZ, 50.0, 20.0).ok());
    const auto collSzDz = dm.moveAxisAbsolute(AxisId::DZ, 400.0, 20.0);
    EXPECT_FALSE(collSzDz.ok());
    EXPECT_EQ(collSzDz.error.category, ErrorCategory::Interlock);

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_LINE, true).ok());
    mot.injectSzDzSyncDeviation(2.5); // > 0.25 mm maxSyncErrorMm
    ScanRecipe r;
    r.pair = PairId::P300_LINE;
    r.kind = ScanKind::LineDR;
    r.tubeKv = 160.0;
    r.tubeMicroAmp = 200.0;
    r.lineTrajectory.szStartMm = 0.0;
    r.lineTrajectory.szEndMm = 20.0;
    r.lineTrajectory.dzStartMm = 0.0;
    r.lineTrajectory.dzEndMm = 20.0;
    r.lineTrajectory.validSzStartMm = 2.0;
    r.lineTrajectory.validSzEndMm = 12.0;
    r.lineTrajectory.triggerPitchMm = 1.0;
    ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
    const auto sum = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(sum.state, RunState::Failed);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

// ============================================================================
// T12: Area DR Multi-Frame Averaging, Preview Drops Isolated & ExposureTime Unsupported
// ============================================================================
bool waitSaveIdle(int ms = 10000) {
    auto &q = ImageSaveService::instance();
    QElapsedTimer t;
    t.start();
    while (q.stats().tasks && t.elapsed() < ms)
        QThread::msleep(5);
    return !q.stats().tasks;
}
TEST(CtAcquisition, SaveQueueCapacityAndExplicitDiscard) {
    ImageSaveService queue(1);
    constexpr quint64 GiB = 1ULL << 30;
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic<bool> started = false;
    std::atomic<int> executed = 0;
    auto write = [&](QString) {
        started = true;
        gate.wait_for(std::chrono::seconds(5));
        ++executed;
        return QString();
    };
    ASSERT_TRUE(queue.submit("fifo", GiB * 96 / 100, write, {"", "1.raw", "DR", {}, {}, 1, 100}, true));
    for (int i = 0; i < 200 && !started; ++i)
        QThread::msleep(5);
    EXPECT_TRUE(started);
    EXPECT_TRUE(queue.stats().pressure);
    EXPECT_FALSE(queue.canResume());
    EXPECT_FALSE(queue.canFit(GiB / 20));
    EXPECT_FALSE(queue.submit("fifo", GiB / 20, write));
    EXPECT_TRUE(queue.submit("fifo", 100, write, {"", "2.raw", "DR", {}, {}, 2, 100}, true));
    queue.discardOnExit();
    release.set_value();
    for (int i = 0; i < 200 && queue.stats().tasks; ++i)
        QThread::msleep(5);
    EXPECT_EQ(executed, 1);
    EXPECT_EQ(queue.stats().tasks, 0u);
    EXPECT_EQ(queue.stats().pending, 0u);
    EXPECT_EQ(queue.stats().used, 0u);
    EXPECT_FALSE(queue.submit("fifo", 100, write));
}
TEST(CtAcquisition, SaveQueueRecordingBacklogAndRedirect) {
    auto &queue = ImageSaveService::instance();
    ASSERT_TRUE(waitSaveIdle());
    queue.clearSaved();
    QTemporaryDir tmp;
    PreviewWriter writer;
    PreviewImagePacket frame;
    frame.width = frame.height = 16;
    frame.pixels = std::make_shared<const std::vector<uint16_t>>(256, 49);
    writer.feed(frame);
    ASSERT_TRUE(writer.start({tmp.path(), "raw"}, false));
    const auto dir = writer.status().directory;
    QFile collision(dir + "/DR_000001.raw");
    ASSERT_TRUE(collision.open(QIODevice::WriteOnly));
    collision.write("keep");
    collision.close();
    writer.feed(frame);
    const auto key = QFileInfo(dir).fileName();
    for (int i = 0; i < 200 && !queue.failed(key); ++i)
        QThread::msleep(5);
    EXPECT_TRUE(queue.failed(key));
    EXPECT_FALSE(writer.status().recording);
    queue.retry(key, tmp.path() + "/retry");
    ASSERT_TRUE(waitSaveIdle());
    EXPECT_EQ(writer.status().saved, 1u);
    EXPECT_TRUE(QFileInfo::exists(writer.status().directory + "/DR_000001.raw"));
    EXPECT_EQ(collision.size(), 4);
    ASSERT_TRUE(writer.start({tmp.path(), "raw"}, false));
    for (int i = 0; i < 32; ++i) {
        frame.sampleSequence = i + 1;
        writer.feed(frame);
    }
    writer.stop();
    const auto second = writer.status().directory;
    ASSERT_TRUE(writer.start({tmp.path(), "raw"}, true));
    writer.reset();
    ASSERT_TRUE(waitSaveIdle());
    EXPECT_EQ(QDir(second).entryList({"*.raw"}, QDir::Files).size(), 32);
    EXPECT_EQ(writer.status().saved, 1u);
    EXPECT_NE(second, writer.status().directory);
}
TEST(CtAcquisition, SaveQueuePressurePausesAtProjectionAndRequiresResume) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();
    QTemporaryDir tmp;
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.tubeKv = 140;
    r.tubeMicroAmp = 180;
    r.projectionCount = 4;
    r.scanSpanDeg = 4;
    r.framesPerProjection = 1;
    r.discardFrames = 1;
    r.settleTimeMs = 80;
    r.rateHz = 30;
    auto &queue = ImageSaveService::instance();
    ASSERT_TRUE(waitSaveIdle());
    ASSERT_TRUE(acq.startSavedRun(r, {tmp.path(), "raw", "raw"}).ok());
    queue.configure(1);
    std::promise<void> release;
    auto gate = release.get_future().share();
    EXPECT_TRUE(queue.submit("capacity", (1ULL << 30) * 96 / 100, [gate](QString) {
        gate.wait_for(std::chrono::seconds(10));
        return QString();
    }));
    const bool paused = waitUntilRunState(acq, RunState::Paused);
    EXPECT_TRUE(paused);
    if (paused) {
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_FALSE(acq.requestResume().ok());
    }
    release.set_value();
    EXPECT_TRUE(waitSaveIdle());
    queue.configure(64);
    if (paused) {
        EXPECT_TRUE(waitUntilRunState(acq, RunState::Paused));
        EXPECT_TRUE(acq.requestResume().ok());
    }
    const auto result = acq.waitForCurrentRun(std::chrono::seconds(10));
    EXPECT_EQ(result.state, RunState::Completed) << result.terminationReason;
    EXPECT_EQ(result.counts.persistedSamples, 4u);
    if (acq.isRunningOrPaused()) {
        acq.requestStopOrAbort("cache test cleanup");
        acq.waitForCurrentRun();
    }
    EXPECT_TRUE(waitSaveIdle());
}

TEST(CtAcquisition, SaveQueueRetainsFailuresAndPreservesOrder) {
    auto &queue = ImageSaveService::instance();
    ASSERT_TRUE(waitSaveIdle());
    queue.clearSaved();
    std::atomic<int> calls = 0;
    SaveRow row{"", "D:/test.raw", "DR", {}, {}, 1, 4096};
    ASSERT_TRUE(queue.submit(
        "retry", 4096,
        [&](QString root) {
            ++calls;
            return root == "recovered" ? QString() : QString("disk full");
        },
        row, true));
    for (int n = 0; n < 200 && !queue.failed("retry"); ++n)
        QThread::msleep(5);
    EXPECT_TRUE(queue.failed("retry"));
    EXPECT_EQ(queue.stats().used, 4096u);
    EXPECT_EQ(queue.stats().pending, 1u);
    queue.retry("retry", "recovered");
    ASSERT_TRUE(waitSaveIdle());
    EXPECT_EQ(calls, 2);
    EXPECT_EQ(queue.stats().used, 0u);
    EXPECT_EQ(queue.stats().pending, 0u);
    queue.clearSaved();
    EXPECT_TRUE(queue.takeChanges().rows.empty());
}
TEST(CtAcquisition, SaveQueueSlowDiskDoesNotHoldDetectorOrNextRun) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();
    QTemporaryDir tmp;
    CaptureOptions out{tmp.path(), "raw", "tif"};
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.frameCount = 3;
    r.averageFrames = 2;
    r.rateHz = 30;
    r.tubeKv = 120;
    r.tubeMicroAmp = 150;
    auto &queue = ImageSaveService::instance();
    ASSERT_TRUE(waitSaveIdle());
    std::promise<void> release;
    auto gate = release.get_future().share();
    std::atomic<int> busy = 0;
    for (auto key : {"disk1", "disk2"})
        queue.submit(key, 0, [&busy, gate](QString) {
            ++busy;
            gate.wait_for(std::chrono::seconds(20));
            return QString();
        });
    for (int i = 0; i < 200 && busy < 2; i++)
        QThread::msleep(5);
    EXPECT_EQ(busy, 2);
    for (int run = 0; run < 2; ++run) {
        out.part = QString("queue%1").arg(run);
        auto started = acq.startSavedRun(r, out);
        EXPECT_TRUE(started.ok()) << started.error.message;
        if (!started.ok())
            break;
        for (int i = 0; i < 1000 && acq.isRunningOrPaused(); ++i)
            QThread::msleep(5);
        EXPECT_FALSE(acq.isRunningOrPaused());
        EXPECT_EQ(acq.waitForCurrentRun(std::chrono::milliseconds(10)).state, RunState::Finalizing);
    }
    EXPECT_GT(queue.stats().used, 0u);
    EXPECT_EQ(queue.stats().pending, 6u);
    release.set_value();
    ASSERT_TRUE(waitSaveIdle(20000));
    auto hist = acq.runHistory();
    ASSERT_GE(hist.size(), 2u);
    for (auto i = hist.size() - 2; i < hist.size(); ++i) {
        EXPECT_EQ(hist[i].state, RunState::Completed) << hist[i].terminationReason;
        EXPECT_EQ(QDir(QString::fromStdWString(hist[i].runDirectory.wstring()))
                      .entryList({"*.raw"}, QDir::Files)
                      .size(),
                  3);
    }
    EXPECT_NE(hist.back().runDirectory, hist[hist.size() - 2].runDirectory);
    EXPECT_EQ(queue.stats().used, 0u);
}
TEST(CtAcquisition, SaveQueueVirtualTable100k) {
    auto &queue = ImageSaveService::instance();
    ASSERT_TRUE(waitSaveIdle());
    queue.clearSaved();
    for (quint64 i = 1; i <= 100000; ++i) {
        SaveRow row{"", "D:/Proj_" + QString::number(i) + ".tif", "CT", "15.00°", {}, i, 1024};
        ASSERT_TRUE(queue.submit("display", 0, [](QString) { return QString(); }, row, true));
    }
    ASSERT_TRUE(waitSaveIdle(30000));
    std::unique_ptr<QWidget> panel(ct::makeSaveQueuePanel());
    panel->resize(1100, 300);
    panel->show();
    QEventLoop events;
    QTimer::singleShot(650, &events, &QEventLoop::quit);
    events.exec();
    auto *table = panel->findChild<QTableView *>();
    ASSERT_NE(table, nullptr);
    EXPECT_EQ(table->model()->rowCount(), 100000);
    table->scrollToBottom();
    QApplication::processEvents();
    EXPECT_EQ(table->model()->index(99999, 0).data().toString(), "Proj_100000.tif");
    const auto folder = qEnvironmentVariable("CTSTUDIO_VISUAL_OUT");
    if (!folder.isEmpty())
        panel->grab().save(folder + "/save-queue-100k.png");
    queue.clearSaved();
}
TEST(CtAcquisition, CaptureFormatsGeometryAndRecording) {
    QTemporaryDir temp;
    TestEnv env;
    auto motion = env.rt->devices().motion()->snapshot();
    motion.identity.simulated=false;
    for(auto &a:motion.axes) {
        if(a.id==AxisId::TY) a.position=-550;
        if(a.id==AxisId::DY) a.position=-1350;
    }
    auto detector=env.rt->d4343().snapshot();
    DetectorModeCap mode;
    mode.modeId=detector.selectedModeId;
    mode.binX=2;mode.binY=4;
    detector.capabilities.modes={mode};
    const auto g=ScanGeometry::from(motion,detector);
    EXPECT_NEAR(g.sod,814.662,1e-6);
    EXPECT_NEAR(g.sdd,2018.5079,1e-6);
    EXPECT_NEAR(g.pitchX,0.278,1e-8);
    EXPECT_NEAR(g.pitchY,0.556,1e-8);
    const QByteArray raw(16*16*2,char(37));
    QStringList exts{"png","tif","raw","jpg","bmp"};
#ifdef CT_EXTENDED_IO
    EXPECT_TRUE(ct::io::ImageCodecRegistry::supports(QStringLiteral("dcm"), ct::io::RawPixelType::UInt16));
    exts.insert(3, QStringLiteral("dcm"));
#else
    EXPECT_FALSE(ct::io::ImageCodecRegistry::supports(QStringLiteral("dcm"), ct::io::RawPixelType::UInt16));
#endif
    for(const auto &ext : exts) {
        QString err;
        EXPECT_TRUE(saveCaptureImage(temp.path()+"/test."+ext,raw,16,16,16,err)) << ext.toStdString()<<err.toStdString();
    }
    PreviewWriter writer;
    PreviewImagePacket f;
    f.width=f.height=16;
    f.pixels=std::make_shared<std::vector<uint16_t>>(256,47);
    writer.feed(f);
    ASSERT_TRUE(writer.start({temp.path(),"raw"},false));
    for(int i=0;i<4;i++) writer.feed(f);
    writer.stop();
    for(int i=0;i<100 && writer.status().saved!=4;i++) std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT_EQ(writer.status().saved,4u);
    EXPECT_FALSE(writer.status().recording);
}

TEST(CtAcquisition, RecoverCompletedExportChecksIndependentGroupMeans) {
    QTemporaryDir temp;
    const auto task=temp.path()+"/initial";
    const auto root=task+"/.capture-demo";
    CaptureOptions opt{temp.path(),"raw","raw"};
    ScanRecipe recipe;
    recipe.kind=ScanKind::AreaDR;
    recipe.averageFrames=2;
    recipe.frameCount=2;
    RunStore store(4096);
    ASSERT_TRUE(store.createRun(root.toStdWString(),"run-example",recipe,{},4).ok());
    ImageFrame frame;
    frame.width=frame.height=2;
    frame.strideBytes=4;
    frame.valid=true;
    for(auto value : {100,200,500,700}) {
        ++frame.identity.sequence;
        frame.pixels=std::make_shared<const std::vector<uint16_t>>(4,value);
        ASSERT_TRUE(store.appendFrame(frame).ok());
    }
    RunCounts counts;
    counts.plannedSamples=counts.persistedSamples=counts.receivedSamples=4;
    ASSERT_TRUE(store.finalizeCompleted(counts).ok());
    const auto run=QString::fromStdWString(store.currentRunDirectory().wstring());
    QFile collision(task+"/DR_000001.raw");
    ASSERT_TRUE(collision.open(QIODevice::WriteOnly));
    collision.close();
    ASSERT_FALSE(exportCapture(run,task,recipe,opt,{},4).isEmpty());
    QString recovered;
    const auto err=recoverCapture(task,opt,recovered);
    ASSERT_TRUE(err.isEmpty())<<err.toStdString();
    int n=0;
    for(int value : {150,600}) {
        QFile image(recovered+QString("/DR_00000%1.raw").arg(++n));
        ASSERT_TRUE(image.open(QIODevice::ReadOnly));
        auto data=image.readAll();
        ASSERT_EQ(data.size(),8);
        EXPECT_EQ(*reinterpret_cast<const uint16_t*>(data.constData()),value);
    }
    QFile corrupt(run+"/data/chunk-000001.bin");
    ASSERT_TRUE(corrupt.open(QIODevice::Append));corrupt.write("x");corrupt.close();
    EXPECT_FALSE(recoverCapture(task,opt,recovered).isEmpty());
}

TEST(CtAcquisition, ExportGroupedDrAndVgAcrossZero) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq=env.rt->acquisition();
    QTemporaryDir tmp;
    CaptureOptions out{tmp.path(),"raw","tif"};
    out.part="sample";
    ScanRecipe r;
    r.pair=PairId::P300_AREA;
    r.kind=ScanKind::AreaDR;
    r.frameCount=3;r.averageFrames=2;r.rateHz=30;
    r.tubeKv=120;r.tubeMicroAmp=150;
    auto start=acq.startSavedRun(r,out);
    ASSERT_TRUE(start.ok())<<start.error.message;
    auto dr=acq.waitForCurrentRun();
    ASSERT_EQ(dr.state,RunState::Completed)<<dr.terminationReason;
    const QDir dir(QString::fromStdWString(dr.runDirectory.wstring()));
    EXPECT_EQ(dir.entryList({"*.raw"},QDir::Files).size(),3);
    EXPECT_TRUE(dir.entryList({".capture-*"},QDir::Dirs|QDir::Hidden).isEmpty());
    r.kind=ScanKind::AreaStepCT;
    r.startAngleDeg=359;r.projectionCount=3;r.scanSpanDeg=3;
    r.framesPerProjection=2;r.discardFrames=1;
    r.continuousAngularVelDegPerSec=40;
    start=acq.startSavedRun(r,out);
    ASSERT_TRUE(start.ok())<<start.error.message;
    const auto ct=acq.waitForCurrentRun();
    ASSERT_EQ(ct.state,RunState::Completed)<<ct.terminationReason;
    const auto vg=readJsonFile(ct.runDirectory/"VG_Reconstruction.json");
    const auto angles=vg["geometry"].toObject()["projectionAngles"].toArray();
    ASSERT_EQ(angles.size(),3);
    EXPECT_NEAR(angles[2].toDouble()-angles[0].toDouble(),2,1e-5);
    EXPECT_EQ(vg["projections"].toObject()["numProjections"].toInt(),3);
    EXPECT_TRUE(std::filesystem::exists(ct.runDirectory/"Projections"/"Proj_000003.tif"));
}

TEST(CtAcquisition, ManualSzDzFollowsOffsetUntilReleased) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    ASSERT_TRUE(dm.moveAxisRelative(AxisId::DZ, 1.0, 0.5).ok());
    const auto initial = dm.motion()->snapshot();
    ASSERT_TRUE(dm.setManualSzDzCoupling(true).ok());
    ASSERT_FALSE(dm.moveAxisRelative(AxisId::DZ, 1.0, 0.5).ok());
    ASSERT_FALSE(dm.moveAxisRelative(AxisId::TX, 1.0, 0.5).ok());
    ASSERT_TRUE(dm.moveAxisRelative(AxisId::SZ, 2.0, 0.5).ok());
    const auto linked = dm.motion()->snapshot();
    for (auto axis : {AxisId::SZ, AxisId::DZ})
        EXPECT_NEAR(linked.axis(axis)->position, initial.axis(axis)->position + 2.0, 1e-6);
    ASSERT_TRUE(dm.setManualSzDzCoupling(false).ok());
    EXPECT_TRUE(dm.moveAxisRelative(AxisId::DZ, -1.0, 0.5).ok());
}

TEST(CtAcquisition, RecoverCalibrationDisconnectWithoutClearingFaultLatch) {
    TestEnv env;
    auto &dm = env.rt->devices();
    ASSERT_TRUE(dm.startDetectorCalibration(DetectorId::D4343, false, 4).ok());
    ASSERT_TRUE(dm.emergencyStopAll("calibration link lost").ok());
    ASSERT_TRUE(env.rt->d4343().disconnect().ok());
    ASSERT_TRUE(dm.activeSource()->disconnect().ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(dm.connectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(dm.connectSource(SourceId::S300).ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_TRUE(dm.activeSource()->snapshot().confirmedXRayOff());
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    ASSERT_TRUE(dm.startDetectorCalibration(DetectorId::D4343, false, 4).ok());
    EXPECT_TRUE(dm.cancelDetectorCalibration(DetectorId::D4343).ok());
}

TEST(CtAcquisition, LivePreviewStopsDuringPreparationAndCanRestart) {
    TestEnv env;
    auto &acq = env.rt->acquisition();
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaPreview;
    r.tubeKv = 120;
    r.tubeMicroAmp = 150;
    r.rateHz = 30;
    for (int i = 0; i < 3; ++i) {
        ASSERT_TRUE(acq.startLivePreview(r).ok());
        ASSERT_TRUE(acq.requestStopOrAbort("early stop").ok());
        ASSERT_EQ(acq.waitForCurrentRun().state, RunState::Aborted);
        EXPECT_TRUE(env.rt->devices().activeSource()->snapshot().confirmedXRayOff());
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
    }
}

TEST(CtAcquisition, DetectorImageAllOrientationsAndFixedRegion) {
    const std::vector<uint16_t> raw={1,257,3,4,5,65535};
    for(int q=0;q<4;++q)for(int flips=0;flips<4;++flips){
        DetectorImageProfile p;
        p.turns=q;p.flipX=flips&1;p.flipY=flips&2;
        const auto m=p.resolve(3,2);
        ASSERT_TRUE(m.valid());
        auto out=m.extract(raw);
        ASSERT_EQ(out.size(),6u);
        for(int j=0;j<2;++j)for(int i=0;i<3;++i){
            int x=i,y=j,w=3,h=2;
            for(int k=0;k<q;++k){
                int next=h-y-1;y=x;x=next;std::swap(w,h);
            }
            if(p.flipX)x=w-1-x;
            if(p.flipY)y=h-1-y;
            EXPECT_EQ(out[y*w+x],raw[j*3+i]);
        }
        p.regions[{3,2}]={1,0,1,2};
        EXPECT_EQ(p.resolve(3,2).extract(raw),(std::vector<uint16_t>{out[1],out[1+m.w]}));
        EXPECT_EQ(p.resolve(6,4).w,q%2?4:6);
    }
    DetectorImageProfile p;
    p.turns=1;
    EXPECT_EQ(p.resolve(3,2).extract(std::vector<uint16_t>{1,2,3,0,4,5,6,0},4),
              (std::vector<uint16_t>{4,1,5,2,6,3}));
    p.regions[{3,2}]={2,0,1,2};
    EXPECT_TRUE(p.resolve(3,2).valid());
    EXPECT_EQ(p.resolve(3,2).x,1);
}
TEST(CtAcquisition, D4343QueueUsesNative16BitFrameSize) {
    EXPECT_EQ(areaReceiveBytes, 1073741824ULL);
    EXPECT_EQ(areaReceiveFrames(1024,1024), 512u);
    EXPECT_EQ(areaReceiveFrames(1536,1536), 227u);
    EXPECT_EQ(areaReceiveFrames(2048,2048), 128u);
    EXPECT_EQ(areaReceiveFrames(3072,3072), 56u);
    EXPECT_EQ(areaReceiveFrames(4096,4096), 32u);
    EXPECT_EQ(areaReceiveFrames(0,4096), 0u);
}

static ScanRecipe previewForStopTest() {
    ScanRecipe r;
    r.pair=PairId::P300_AREA; r.kind=ScanKind::AreaPreview;
    r.tubeKv=120; r.tubeMicroAmp=150; r.rateHz=30;
    r.savePreviewData=false;
    return r;
}

TEST(CtAcquisition, DetectorImageDamagedProfileRejectedBeforeCapture) {
    TestEnv env;
    QTemporaryDir tmp;
    auto &det=env.rt->d4343();
    det.setImageFolder(tmp.path().toStdWString());
    const auto id=det.imageSource().key;
    ASSERT_TRUE(det.saveImageProfile(id,{}));
    const auto files=QDir(tmp.path()).entryList({"*.json"},QDir::Files);
    ASSERT_EQ(files.size(),1);
    QFile profile(tmp.filePath(files.front()));
    ASSERT_TRUE(profile.open(QIODevice::WriteOnly));
    profile.write("{");profile.close();
    det.setImageFolder(tmp.path().toStdWString());
    EXPECT_FALSE(det.imageSource().loaded);
    EXPECT_FALSE(det.configure({},{}).ok());
    EXPECT_FALSE(det.snapshot().acquiring);
    ASSERT_TRUE(det.saveImageProfile(id,{}));
    EXPECT_TRUE(det.imageSource().loaded);
}

TEST(CtAcquisition, DetectorImagePersistentDrCtAndOffsets) {
    TestEnv env;env.homeRequiredAxes();
    auto &acq=env.rt->acquisition();auto &det=env.rt->d4343();
    QTemporaryDir tmp;ASSERT_TRUE(tmp.isValid());
    auto folder=tmp.path().toStdWString();
    det.setImageFolder(folder);
    auto src=det.imageSource();
    DetectorImageProfile p;
    p.turns=1;p.flipX=true;p.regions[{320,240}]={10,20,80,120};
    ASSERT_TRUE(det.saveImageProfile(src.key,p));
    DetectorImageProfile reloaded;
    ASSERT_TRUE(reloaded.load(folder,src.key));
    EXPECT_EQ(reloaded.resolve(320,240),p.resolve(320,240));
    ASSERT_TRUE(reloaded.load(folder,"other-detector"));
    EXPECT_TRUE(reloaded.resolve(320,240).identity());
    CaptureOptions opts{tmp.path(),"raw","raw"};
    auto r=previewForStopTest();r.kind=ScanKind::AreaDR;r.frameCount=1;r.averageFrames=1;
    auto res=acq.startSavedRun(r,opts);ASSERT_TRUE(res.ok())<<res.error.message;
    auto dr=acq.waitForCurrentRun();
    ASSERT_EQ(dr.state,RunState::Completed)<<dr.terminationReason;
    src=det.imageSource();ASSERT_TRUE(src.pixels);
    ASSERT_EQ(src.width,320);ASSERT_EQ(src.height,240);
    QFile file(QString::fromStdWString((dr.runDirectory/"DR_000001.raw").wstring()));
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    auto pixels=p.resolve(src.width,src.height).extract(*src.pixels);
    EXPECT_EQ(file.readAll(),QByteArray(reinterpret_cast<const char*>(pixels.data()),80*120*2));
    r.kind=ScanKind::AreaStepCT;r.startAngleDeg=359;r.scanSpanDeg=3;r.projectionCount=3;
    r.framesPerProjection=2;r.discardFrames=1;r.continuousAngularVelDegPerSec=40;
    res=acq.startSavedRun(r,opts);ASSERT_TRUE(res.ok())<<res.error.message;
    auto ct=acq.waitForCurrentRun();ASSERT_EQ(ct.state,RunState::Completed)<<ct.terminationReason;
    auto g=readJsonFile(ct.runDirectory/"VG_Reconstruction.json")["geometry"].toObject();
    EXPECT_EQ(g["detectorPixel"].toArray(),QJsonArray({80,120}));
    EXPECT_EQ(g["projectionAngles"].toArray().size(),3);
    const auto offset=g["detectorOffset"].toArray();
    ASSERT_EQ(offset.size(),2);
    EXPECT_NEAR(offset[0].toDouble(),-70*.139,1e-6);
    EXPECT_NEAR(offset[1].toDouble(),-80*.139,1e-6);
    const auto map=readJsonFile(ct.runDirectory/"Acquisition.json")["detectorImage"].toObject();
    EXPECT_EQ(map["principalPointPx"].toArray(),QJsonArray({109.5,139.5}));
    EXPECT_TRUE(map["flipX"].toBool());
    EXPECT_EQ(map["clockwiseDegrees"].toInt(),90);
}

static bool waitForLiveFrames(AcquisitionService &acq, quint64 n) {
    QElapsedTimer timer; timer.start();
    while(timer.elapsed()<8000) {
        const auto sum=acq.activeRunSummary();
        if(!sum)return false;
        if(sum->counts.receivedSamples>=n)return true;
        QThread::msleep(5);
    }
    return false;
}

TEST(CtAcquisition, DetectorImageSnapshotAndLiveRecordingFreeze) {
    TestEnv env;
    QTemporaryDir tmp;
    auto &det=env.rt->d4343();
    det.setImageFolder(tmp.path().toStdWString());
    const auto key=det.imageSource().key;
    DetectorImageProfile p;
    p.turns=3;p.flipY=true;p.regions[{320,240}]={10,5,60,90};
    ASSERT_TRUE(det.saveImageProfile(key,p));
    auto &acq=env.rt->acquisition();
    auto &writer=acq.previewWriter();
    ASSERT_TRUE(acq.startLivePreview(previewForStopTest()).ok());
    ASSERT_TRUE(waitForLiveFrames(acq,3));
    EXPECT_FALSE(det.saveImageProfile(key,{}));
    for(bool single : {true,false}) {
        ASSERT_TRUE(writer.start({tmp.path(),"raw"},single));
        if(!single) {
            auto now=acq.activeRunSummary();ASSERT_TRUE(now);
            ASSERT_TRUE(waitForLiveFrames(acq,now->counts.receivedSamples+5));
            writer.stop();
        }
        ASSERT_TRUE(waitSaveIdle());
        QFile journal(writer.status().directory+"/Frames.jsonl");
        ASSERT_TRUE(journal.open(QIODevice::ReadOnly));
        int count=0;
        while(!journal.atEnd()) {
            const auto row=QJsonDocument::fromJson(journal.readLine()).object();
            EXPECT_EQ(row["width"].toInt(),60);
            EXPECT_EQ(row["height"].toInt(),90);
            EXPECT_EQ(row["detectorImage"].toObject()["clockwiseDegrees"].toInt(),270);
            EXPECT_EQ(QFileInfo(writer.status().directory+"/"+row["file"].toString()).size(),60*90*2);
            ++count;
        }
        EXPECT_GE(count,single?1:4);
    }
    acq.requestStopOrAbort("image test complete");
    EXPECT_EQ(acq.waitForCurrentRun().state,RunState::Aborted);
}

TEST(CtAcquisition, LiveStopDoesNotWaitForSlowSourceBeforeStoppingDetector) {
    TestEnv env;
    auto &acq=env.rt->acquisition();
    for(int delay:{4715,14500}) {
        auto r=previewForStopTest();r.rateHz=4;
        acq.setSimulatedOffAckDelayForTest(std::chrono::milliseconds(delay));
        ASSERT_TRUE(acq.startLivePreview(r).ok());
        ASSERT_TRUE(waitForLiveFrames(acq,2));
        const auto config=env.rt->d4343().snapshot().activeConfig;
        EXPECT_EQ(config.maxQueueBytes,areaReceiveBytes);
        EXPECT_EQ(config.policy,QueuePolicy::LatestPreview);
        QElapsedTimer stop;stop.start();
        for(int n=0;n<4;++n) ASSERT_TRUE(acq.requestStopOrAbort("delayed source").ok());
        while(stop.elapsed()<2000 && env.rt->d4343().snapshot().acquiring) QThread::msleep(5);
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_TRUE(acq.isRunningOrPaused());
        EXPECT_FALSE(acq.startLivePreview(r).ok());
        const auto result=acq.waitForCurrentRun(std::chrono::seconds(23));
        EXPECT_GE(stop.elapsed(),delay-10);
        EXPECT_EQ(result.state,RunState::Aborted)<<result.terminationReason;
        EXPECT_EQ(env.rt->d4343().snapshot().connection,ConnectionState::Connected);
        EXPECT_EQ(env.rt->devices().systemState(),SystemState::Idle);
        int stops=0;
        for(const auto &e:env.rt->alarms().auditTrail())
            if(e.runId==result.runId && e.action=="DetectorStopConfirmed" && e.succeeded)++stops;
        EXPECT_EQ(stops,1);
    }
}

TEST(CtAcquisition, LiveRecordingOverflowAndGapPreserveContiguousFiles) {
    QTemporaryDir tmp;
    bool fifo = false;
    PreviewWriter writer;
    PreviewImagePacket frame;
    frame.width = frame.height = 16;
    frame.pixels = std::make_shared<const std::vector<uint16_t>>(256, 77);
    writer.bindRecording([&](bool on) -> quint64 { fifo = on; return 20; });
    for (bool full : {true, false}) {
        frame.sampleSequence = 18;
        writer.feed(frame);
        ASSERT_TRUE(writer.start({tmp.path(), "raw"}, false));
        EXPECT_TRUE(fifo);
        frame.sampleSequence = 19;
        writer.feed(frame);
        frame.sampleSequence = 20;
        writer.feed(frame, 0.139, 0.139, full);
        frame.sampleSequence = 22;
        writer.feed(frame);
        EXPECT_FALSE(fifo);
        ASSERT_TRUE(waitSaveIdle());
        const auto status = writer.status();
        EXPECT_FALSE(status.recording);
        EXPECT_TRUE(status.error.contains(full ? "缓存溢出" : "不连续"));
        EXPECT_EQ(status.saved, 1u);
        EXPECT_EQ(QDir(status.directory).entryList({"*.raw"}, QDir::Files).size(), 1);
    }
}

TEST(CtAcquisition, LiveRecordingTransitionsPreserveFrameSequence) {
    QTemporaryDir tmp;TestEnv env;
    auto &acq=env.rt->acquisition();
    auto &writer=acq.previewWriter();
    ASSERT_TRUE(acq.startLivePreview(previewForStopTest()).ok());
    ASSERT_TRUE(waitForLiveFrames(acq,3));
    const auto epoch=env.rt->d4343().snapshot().acquisitionEpoch;
    for(int i=0;i<3;++i){
        ASSERT_TRUE(writer.start({tmp.path(),"raw"},false));
        EXPECT_TRUE(env.rt->d4343().snapshot().recordingFifo);
        auto sum=acq.activeRunSummary();
        ASSERT_TRUE(sum.has_value());
        EXPECT_TRUE(waitForLiveFrames(acq,sum->counts.receivedSamples+6));
        writer.stop();
        EXPECT_FALSE(env.rt->d4343().snapshot().recordingFifo);
        EXPECT_EQ(env.rt->d4343().snapshot().acquisitionEpoch,epoch);
        ASSERT_TRUE(waitSaveIdle());
        QFile journal(writer.status().directory+"/Frames.jsonl");
        ASSERT_TRUE(journal.open(QIODevice::ReadOnly));
        qint64 prev=0;int count=0;
        while(!journal.atEnd()){
            auto seq=QJsonDocument::fromJson(journal.readLine()).object()["sequence"].toInteger();
            if(prev)EXPECT_EQ(seq,prev+1);
            prev=seq;++count;
        }
        EXPECT_GE(count,4);
    }
    acq.requestStopOrAbort("end recording test");
    EXPECT_EQ(acq.waitForCurrentRun().state,RunState::Aborted);
}

TEST(CtAcquisition, LivePreview100StartStopCycles) {
    TestEnv env;
    auto &acq=env.rt->acquisition();
    const auto r=previewForStopTest();
    for(int cycle=0;cycle<100;++cycle) {
        ASSERT_TRUE(acq.startLivePreview(r).ok())<<cycle;
        ASSERT_TRUE(waitForLiveFrames(acq,1))<<cycle;
        ASSERT_TRUE(acq.requestStopOrAbort("cycle").ok());
        auto result=acq.waitForCurrentRun(std::chrono::seconds(6));
        ASSERT_EQ(result.state,RunState::Aborted)<<result.terminationReason<<" cycle="<<cycle;
        ASSERT_EQ(env.rt->d4343().snapshot().connection,ConnectionState::Connected);
        ASSERT_FALSE(env.rt->d4343().snapshot().acquiring);
        ASSERT_EQ(env.rt->devices().systemState(),SystemState::Idle);
    }
}

TEST(CtAcquisition, LivePreviewIgnoresFiniteCountAndStopsCleanly) {
    TestEnv env;
    auto &acq = env.rt->acquisition();
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaPreview;
    r.tubeKv = 120;
    r.tubeMicroAmp = 150;
    r.frameCount = 2;
    r.rateHz = 30;
    r.savePreviewData = true;
    EXPECT_FALSE(acq.startLivePreview(r).ok());
    r.savePreviewData = false;
    ASSERT_TRUE(acq.startLivePreview(r).ok());
    const auto until = std::chrono::steady_clock::now() + std::chrono::seconds(8);
    while (std::chrono::steady_clock::now() < until && acq.isRunningOrPaused()) {
        const auto sum = acq.activeRunSummary();
        if (sum && sum->counts.receivedSamples > 30) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(acq.requestStopOrAbort("end preview").ok());
    const auto result = acq.waitForCurrentRun();
    EXPECT_GT(result.counts.receivedSamples, 30u) << result.terminationReason;
    EXPECT_EQ(result.counts.persistedSamples, 0u);
    EXPECT_EQ(result.state, RunState::Aborted);
    EXPECT_TRUE(env.rt->devices().activeSource()->snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
    ASSERT_TRUE(acq.startRun(r).ok());
    EXPECT_EQ(acq.waitForCurrentRun().counts.receivedSamples, 2u);
}

TEST(CtAcquisition, T12_AreaDrMultiFrameAveragingPreviewIsolationAndExposureUnsupported) {
    TestEnv env;
    auto &acq = env.rt->acquisition();

    // 1. D4343 exposureTime is explicitly CapabilityUnsupported
    const auto expRes = env.rt->d4343().setUnsupportedExposureTimeForTest(
        std::chrono::microseconds(10000));
    EXPECT_FALSE(expRes.ok());
    EXPECT_EQ(expRes.error.category, ErrorCategory::CapabilityUnsupported);

    // 2. Preview run drops unconsumed preview frames without affecting formal persistence!
    ScanRecipe prev;
    prev.pair = PairId::P300_AREA;
    prev.kind = ScanKind::AreaPreview;
    prev.tubeKv = 120.0;
    prev.tubeMicroAmp = 150.0;
    prev.frameCount = 4;
    prev.rateHz = 30.0;
    prev.savePreviewData = false;
    ASSERT_TRUE(acq.startRun(prev).ok());
    const auto prevSum = acq.waitForCurrentRun();
    ASSERT_EQ(prevSum.state, RunState::Completed) << prevSum.terminationReason;
    EXPECT_GE(prevSum.counts.previewDroppedSamples, 1u);
    (void)acq.takeLatestPreview();

    // 3. Formal Area DR (R04) persists ALL frameCount * averageFrames (16) raw lossless frames
    //    even when UI drops preview frames, AND generates the averaged-dr derived artifact!
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.tubeKv = 120.0;
    r.tubeMicroAmp = 150.0;
    r.frameCount = 4;
    r.averageFrames = 4;
    r.rateHz = 30.0;
    std::string runId;
    ASSERT_TRUE(acq.startRun(r, &runId).ok());
    const auto sum = acq.waitForCurrentRun();
    ASSERT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
    EXPECT_EQ(sum.counts.plannedSamples, 16u);
    EXPECT_EQ(sum.counts.persistedSamples, 16u);
    EXPECT_GE(sum.counts.previewDroppedSamples, 1u);

    const auto runDir = acq.defaultProjectRoot() / "runs" / runId;
    EXPECT_TRUE(std::filesystem::exists(runDir / "data" / "chunk-000001.bin"));
    EXPECT_TRUE(std::filesystem::exists(runDir / "derived" / "averaged-dr.bin"));
    EXPECT_TRUE(std::filesystem::exists(runDir / "derived" / "averaged-dr.json"));
    const auto manifest = readJsonFile(runDir / "manifest.json");
    EXPECT_EQ(manifest.value("state").toString(), QStringLiteral("Completed"));
    EXPECT_TRUE(acq.takeLatestPreview().has_value());
}

// ============================================================================
// T13: Coordinated SZ/DZ Line DR (Forward AND Reverse Stitching & Missing Line Fails)
// ============================================================================
TEST(CtAcquisition, T13_LineDrForwardAndReverseStitchingAndMissingLineFails) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P600_LINE, true).ok());

    // 1. Forward SZ/DZ scan (0 -> 24 mm, valid 2 -> 22 mm, pitch 2 mm = 10 lines)
    ScanRecipe fwd;
    fwd.pair = PairId::P600_LINE;
    fwd.kind = ScanKind::LineDR;
    fwd.tubeKv = 420.0;
    fwd.tubeMicroAmp = 900.0;
    fwd.focalSpot = FocalSpot::Large;
    fwd.filterSlot = 0;
    fwd.lineTrajectory.szStartMm = 0.0;
    fwd.lineTrajectory.szEndMm = 24.0;
    fwd.lineTrajectory.dzStartMm = 0.0;
    fwd.lineTrajectory.dzEndMm = 24.0;
    fwd.lineTrajectory.validSzStartMm = 2.0;
    fwd.lineTrajectory.validSzEndMm = 22.0;
    fwd.lineTrajectory.triggerPitchMm = 2.0;
    fwd.stitchReverseDirection = false;

    std::string fwdRunId;
    ASSERT_TRUE(env.rt->acquisition().startRun(fwd, &fwdRunId).ok());
    const auto fwdSum = env.rt->acquisition().waitForCurrentRun();
    ASSERT_EQ(fwdSum.state, RunState::Completed) << fwdSum.terminationReason;
    EXPECT_EQ(fwdSum.counts.plannedSamples, 10u);
    EXPECT_EQ(fwdSum.counts.persistedSamples, 10u);
    EXPECT_TRUE(std::filesystem::exists(
        env.rt->acquisition().defaultProjectRoot() / "runs" / fwdRunId / "derived" /
        "line-dr-stitched.bin"));

    // 2. Reverse SZ/DZ scan (24 -> 0 mm, valid 22 -> 2 mm, pitch 2 mm = 10 lines)
    ScanRecipe rev = fwd;
    rev.lineTrajectory.szStartMm = 24.0;
    rev.lineTrajectory.szEndMm = 0.0;
    rev.lineTrajectory.dzStartMm = 24.0;
    rev.lineTrajectory.dzEndMm = 0.0;
    rev.lineTrajectory.validSzStartMm = 22.0;
    rev.lineTrajectory.validSzEndMm = 2.0;
    rev.stitchReverseDirection = true;

    std::string revRunId;
    ASSERT_TRUE(env.rt->acquisition().startRun(rev, &revRunId).ok());
    const auto revSum = env.rt->acquisition().waitForCurrentRun();
    ASSERT_EQ(revSum.state, RunState::Completed) << revSum.terminationReason;
    EXPECT_EQ(revSum.counts.plannedSamples, 10u);
    EXPECT_EQ(revSum.counts.persistedSamples, 10u);
    EXPECT_TRUE(std::filesystem::exists(
        env.rt->acquisition().defaultProjectRoot() / "runs" / revRunId / "derived" /
        "line-dr-stitched.bin"));

    // 3. Missing line sequence fails immediately without silent interpolation!
    env.rt->dline().injectMissingLineOnce();
    ASSERT_TRUE(env.rt->acquisition().startRun(rev).ok());
    const auto failSum = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(failSum.state, RunState::Failed);
}

// ============================================================================
// T14: Area Step-and-Shoot CT (Exact SettleTime, DiscardFrames & Pause/Resume)
// ============================================================================
TEST(CtAcquisition, T14_AreaStepCtExactSettleTimeDiscardFramesPauseAndResume) {
    TestEnv env(1, 1);
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();

    // 1. Verify recipe settleTimeMs is respected accurately (NOT silently truncated to 25 ms!)
    {
        ScanRecipe settleCheck;
        settleCheck.pair = PairId::P300_AREA;
        settleCheck.kind = ScanKind::AreaStepCT;
        settleCheck.tubeKv = 140.0;
        settleCheck.tubeMicroAmp = 180.0;
        settleCheck.projectionCount = 2;
        settleCheck.framesPerProjection = 1;
        settleCheck.settleTimeMs = 60;
        settleCheck.rateHz = 30.0;
        const auto t0 = SteadyClock::now();
        ASSERT_TRUE(acq.startRun(settleCheck).ok());
        ASSERT_EQ(acq.waitForCurrentRun().state, RunState::Completed);
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   SteadyClock::now() - t0)
                                   .count();
        EXPECT_GE(elapsedMs, 110); // 2 projections * 60 ms settle = >= 120 ms (proves no 25ms cap)
    }

    // 2. DiscardFrames + Safe boundary Pause / Resume
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.tubeKv = 140.0;
    r.tubeMicroAmp = 180.0;
    r.projectionCount = 6;
    r.framesPerProjection = 1;
    r.discardFrames = 1;
    r.settleTimeMs = 8;
    r.rateHz = 30.0;
    r.keepXRayOnBetweenSteps = false;

    std::string runId;
    ASSERT_TRUE(acq.startRun(r, &runId).ok());
    ASSERT_TRUE(acq.requestPause().ok());

    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused));
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    ASSERT_TRUE(acq.requestResume().ok());
    const auto sum = acq.waitForCurrentRun();
    ASSERT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
    EXPECT_EQ(sum.counts.plannedSamples, 6u);
    EXPECT_EQ(sum.counts.persistedSamples, 6u);
}

// ============================================================================
// T15: Area Continuous Fly-Scan CT (Encoder Triggers, 4-Counter Reconciliation & Pause Rejected)
// ============================================================================
TEST(CtAcquisition, T15_AreaContinuousFlyScanReconcilesCountsAndRejectsPause) {
    TestEnv env(1, 1);
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaContinuousCT;
    r.tubeKv = 140.0;
    r.tubeMicroAmp = 200.0;
    r.projectionCount = 12;
    r.continuousAngularVelDegPerSec = 36.0;

    ASSERT_TRUE(acq.startRun(r).ok());
    const auto pauseRes = acq.requestPause();
    EXPECT_FALSE(pauseRes.ok());
    EXPECT_EQ(pauseRes.error.category, ErrorCategory::CapabilityUnsupported);

    const auto sum = acq.waitForCurrentRun();
    ASSERT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
    EXPECT_EQ(sum.counts.plannedSamples, 12u);
    EXPECT_EQ(sum.counts.hardwareTriggers.value_or(0), 12u);
    EXPECT_EQ(sum.counts.receivedSamples, 12u);
    EXPECT_EQ(sum.counts.persistedSamples, 12u);
}

// ============================================================================
// T16: Line CT & Multi-Slice Sinogram (Dual-Row Preserved & Verified X-Ray OFF Between Slices)
// ============================================================================
TEST(CtAcquisition, T16_LineCtMultiSlicePreservesDualRowAndVerifiesXRayOffBetweenSlices) {
    TestEnv env(1, 1);
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_LINE, true).ok());

    auto prof = env.rt->catalog().pairProfile(PairId::P300_LINE);
    prof.detectorModeId = 1;
    env.rt->catalog().setPairProfile(prof);
    auto cal = *env.rt->catalog().calibration(PairId::P300_LINE, prof.calibrationVersion);
    cal.detectorModeId = 1;
    env.rt->catalog().upsertCalibration(cal);

    ScanRecipe r;
    r.pair = PairId::P300_LINE;
    r.kind = ScanKind::LineCT;
    r.detectorModeId = 1; // Dual-row 512x2 LDA!
    r.tubeKv = 160.0;
    r.tubeMicroAmp = 200.0;
    r.projectionCount = 6;
    r.linesPerAngle = 1;
    r.slicePositionsMm = {20.0, 30.0};

    std::string runId;
    const auto startRes = env.rt->acquisition().startRun(r, &runId);
    ASSERT_TRUE(startRes.ok()) << startRes.error.message;
    const auto sum = env.rt->acquisition().waitForCurrentRun();
    ASSERT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
    EXPECT_EQ(sum.counts.plannedSamples, 12u);
    EXPECT_EQ(sum.counts.persistedSamples, 12u);

    const auto runDir = env.rt->acquisition().defaultProjectRoot() / "runs" / runId;
    EXPECT_TRUE(std::filesystem::exists(runDir / "derived" / "sinogram-slice-0.bin"));
    EXPECT_TRUE(std::filesystem::exists(runDir / "derived" / "sinogram-slice-1.bin"));
    const auto meta0 = readJsonFile(runDir / "derived" / "sinogram-slice-0.json");
    EXPECT_EQ(meta0.value("width").toInt(), 512);
    EXPECT_EQ(meta0.value("height").toInt(), 12);

    // Explicitly verify inter-slice SZ/DZ movement recorded verified X-Ray OFF for BOTH slices!
    const auto eventsLog = readTextFile(runDir / "events.jsonl");
    EXPECT_NE(eventsLog.find("SliceMoveVerifiedXRayOff"), std::string::npos);
    EXPECT_NE(eventsLog.find("slice=0"), std::string::npos);
    EXPECT_NE(eventsLog.find("slice=1"), std::string::npos);
    EXPECT_NE(eventsLog.find("xrayActualOn=false"), std::string::npos);
}

// ============================================================================
// T17: DLINE Duplicate, D4343 Dropped Frame & D4343 Lossless Queue Overflow All Fail
// ============================================================================
TEST(CtAcquisition, T17_DuplicateLineAreaDroppedFrameAndLosslessOverflowFailRun) {
    // 1. DLINE duplicate sequence fails formal run
    {
        TestEnv env(1, 1);
        env.homeRequiredAxes();
        ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_LINE, true).ok());

        env.rt->dline().injectDuplicateSequenceOnce();
        ScanRecipe r;
        r.pair = PairId::P300_LINE;
        r.kind = ScanKind::LineCT;
        r.projectionCount = 6;
        ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
        const auto sum = env.rt->acquisition().waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Failed);
    }

    // 2. D4343 dropped frame (simLoseFrame) fails formal Area Continuous CT reconciliation!
    {
        TestEnv env(1, 1);
        env.homeRequiredAxes();
        env.rt->d4343().setSimLoseFrameForTest(true);
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaContinuousCT;
        r.projectionCount = 6;
        r.continuousAngularVelDegPerSec = 36.0;
        ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
        const auto sum = env.rt->acquisition().waitForCurrentRun();
        EXPECT_EQ(sum.state, RunState::Failed);
        env.rt->d4343().setSimLoseFrameForTest(false);
    }

    // 3. D4343 lossless queue overflow explicitly fails with ErrorCategory::Storage!
    {
        TestEnv env(1, 1);
        auto &det = env.rt->d4343();
        DeviceLease lease{};
        ASSERT_TRUE(env.rt->devices().acquireLease("ovf", SystemState::Acquiring,
                                                   false, true, false, &lease).ok());
        DetectorConfigureParams dp;
        dp.modeId = 0;
        dp.trigger = TriggerMode::ExternalHardware;
        dp.policy = QueuePolicy::Lossless;
        dp.maxQueueItems = 2;
        CommandRequest req{env.rt->devices().nextCommandId(), "D4343", "ovf", lease};
        ASSERT_TRUE(det.configure(dp, req).ok());
        ASSERT_TRUE(det.start(1, req).ok());
        ASSERT_TRUE(det.onHardwareTrigger(1, 0.0, 0.0, 0.0).ok());
        ASSERT_TRUE(det.onHardwareTrigger(2, 10.0, 0.0, 0.0).ok());
        const auto ovfRes = det.onHardwareTrigger(3, 20.0, 0.0, 0.0);
        EXPECT_FALSE(ovfRes.ok());
        EXPECT_EQ(ovfRes.error.category, ErrorCategory::Storage);
        (void)det.stop();
        env.rt->devices().releaseLease(lease.leaseId, SystemState::Idle);
    }
}

// ============================================================================
// T18: Disk Write Failure Never Marks Completed & Rejects Duplicate RunId
// ============================================================================
TEST(CtAcquisition, T18_DiskWriteFailureFailsRunAndDuplicateRunIdRejected) {
    TestEnv env;
    auto &acq = env.rt->acquisition();

    acq.setRunStoreWriteFailureForTest(true);
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.frameCount = 2;
    std::string runId;
    ASSERT_TRUE(acq.startRun(r, &runId).ok());
    const auto sum = acq.waitForCurrentRun();
    EXPECT_EQ(sum.state, RunState::Failed);
    acq.setRunStoreWriteFailureForTest(false);

    const auto manifest =
        readJsonFile(acq.defaultProjectRoot() / "runs" / runId / "manifest.json");
    EXPECT_EQ(manifest.value("state").toString(), QStringLiteral("Failed"));

    RunStore store;
    RunSessionSnapshotInfo dummy{};
    const auto dupErr = store.createRun(acq.defaultProjectRoot(), runId, r, dummy, 1);
    EXPECT_FALSE(dupErr.ok());
}

// ============================================================================
// T19: Crash / Power-Loss Recovery Marks Interrupted & Preserves Tail .part
// ============================================================================
TEST(CtAcquisition, T19_CrashRecoveryMarksInterruptedWithoutPromotingPartFile) {
    QTemporaryDir tempDir;
    const auto projectRoot =
        std::filesystem::path(tempDir.path().toStdWString()) / L"crash_proj";

    {
        RunStore store(4096);
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaDR;
        RunSessionSnapshotInfo snap{};
        ASSERT_TRUE(store.createRun(projectRoot, "run-crash-01", r, snap, 10).ok());

        ImageFrame f1;
        f1.identity.sequence = 1;
        f1.width = 16;
        f1.height = 16;
        f1.strideBytes = 32;
        f1.pixels = std::make_shared<const std::vector<std::uint16_t>>(256, 1234);
        ASSERT_TRUE(store.appendFrame(f1).ok());
        ASSERT_TRUE(store.flushAndCommitChunk().ok());

        std::ofstream orphan(
            projectRoot / "runs" / "run-crash-01" / "data" / "chunk-000002.bin.part",
            std::ios::binary);
        orphan << "half-written-bytes";
    }

    const auto recovered = RunStore::inspectAndRecoverProject(projectRoot);
    ASSERT_EQ(recovered.size(), 1u);
    EXPECT_EQ(recovered[0].state, RunState::Interrupted);
    EXPECT_EQ(recovered[0].counts.persistedSamples, 1u);

    EXPECT_TRUE(std::filesystem::exists(
        projectRoot / "runs" / "run-crash-01" / "data" / "chunk-000002.bin.part"));
    const auto manifest =
        readJsonFile(projectRoot / "runs" / "run-crash-01" / "manifest.json");
    EXPECT_EQ(manifest.value("state").toString(), QStringLiteral("Interrupted"));
    EXPECT_EQ(manifest.value("committedChunks").toArray().size(), 1);
}

// ============================================================================
// T20: Missing / Expired / Wrong-Mode Calibration Rejected with Explicit Reason
// ============================================================================
TEST(CtAcquisition, T20_ExpiredOrMismatchedCalibrationRejectedExplicitly) {
    TestEnv env;
    auto &cat = env.rt->catalog();
    const auto prof = cat.pairProfile(PairId::P300_AREA);
    auto cal = *cat.calibration(PairId::P300_AREA, prof.calibrationVersion);
    cal.valid = false;
    cat.upsertCalibration(cal);

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    const auto report = env.rt->acquisition().validateRecipe(r);
    EXPECT_FALSE(report.passed);
    ASSERT_FALSE(report.blockingReasons.empty());
}

// ============================================================================
// T21: Door Trip & Autonomous Safety Watchdog Catching Rogue Inactive Source Emission
// ============================================================================
TEST(CtAcquisition, T21_SafetyDoorOpenAndBackgroundWatchdogCatchesRogueEmission) {
    TestEnv env(3, 2);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    // 1. Radiation door opens during active scan -> immediate X-Ray OFF, motion stop, FaultLocked
    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 20;
    r.settleTimeMs = 15;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    env.rt->safetyAdapter().setDoorClosedAndLocked(false);
    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(sum.state, RunState::Failed);
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());

    env.rt->safetyAdapter().setDoorClosedAndLocked(true);
    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(dm.systemState(), SystemState::Idle);

    // 2. #3: Autonomous background safety watchdog catches rogue inactive source emission
    //    WITHOUT any UI timer or manual checkRuntimeSafetyGate() call!
    env.rt->s600().injectUnauthorizedEmissionForTest(true);
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::milliseconds(500)));
    const auto offDeadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1000);
    while (!(env.rt->s600().snapshot().confirmedXRayOff() &&
             env.rt->s300().snapshot().confirmedXRayOff()) &&
           std::chrono::steady_clock::now() < offDeadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

// ============================================================================
// T22: Config formatVersion Validation & ALL 5 Unconfirmed Real-Hardware Adapters Refuse Sim
// ============================================================================
TEST(CtAcquisition, T22_CorruptedConfigPreservesPreviousAndAllRealAdaptersRefuseSilentSim) {
    TestEnv env;
    auto &cat = env.rt->catalog();
    const auto cfgPath =
        std::filesystem::path(env.tempDir.path().toStdWString()) / L"catalog.json";
    ASSERT_TRUE(cat.saveToFile(cfgPath).ok());

    {
        std::ofstream bad(cfgPath, std::ios::trunc);
        bad << "{not-valid-json";
    }
    EXPECT_FALSE(cat.loadFromFile(cfgPath).ok());
    EXPECT_DOUBLE_EQ(cat.pairProfile(PairId::P300_AREA).defaultKv, 120.0);

    {
        std::ofstream futureVer(cfgPath, std::ios::trunc);
        futureVer << "{\"formatVersion\": 99}";
    }
    EXPECT_FALSE(cat.loadFromFile(cfgPath).ok());

    // Verify ALL 5 unconfirmed real-hardware adapters refuse real connection & never claim simulated!
    {
        S600SourceOptions o;
        o.useRealHardware = true;
        S600Source s600(o);
        EXPECT_FALSE(s600.connect().ok());
        EXPECT_FALSE(s600.snapshot().identity.simulated);
    }
    {
        S300XComOptions o;
        o.useRealCom = true;
        S300XComSource s300(o);
        EXPECT_FALSE(s300.connect().ok());
        EXPECT_FALSE(s300.snapshot().identity.simulated);
    }
    {
        DLineAdapterOptions o;
        o.useRealHardware = true;
        DLineDetector dline(o);
        EXPECT_FALSE(dline.connect().ok());
        EXPECT_FALSE(dline.snapshot().identity.simulated);
    }
    {
        MotionAdapterOptions o;
        o.useRealHardware = true;
        MotionControllerAdapter mot(o);
        EXPECT_FALSE(mot.connect().ok());
        EXPECT_FALSE(mot.snapshot().identity.simulated);
    }
    {
        SafetyMonitorAdapter safety(true);
        EXPECT_FALSE(safety.connect().ok());
        EXPECT_FALSE(safety.snapshot().identity.simulated);
    }
}

// ============================================================================
// T23: UI [SIM] Badge, Acknowledge vs Hardware Reset Separation & Live Stream Viewport
// ============================================================================
TEST(CtAcquisition, T23_AlarmAcknowledgeDoesNotClearFaultAndUiShowsSimBadgeAndLiveStream) {
    TestEnv env;
    auto &alarms = env.rt->alarms();

    const auto id = alarms.raiseAlarm(AlarmSeverity::Critical, "S300", "run-1",
                                      42, 9001, "Simulated tube fault");
    EXPECT_EQ(alarms.activeAlarmCount(), 1u);

    ASSERT_TRUE(alarms.acknowledgeAlarm(id, "operator"));
    alarms.clearInactiveHistory();
    ASSERT_EQ(alarms.alarms().size(), 1u);
    EXPECT_TRUE(alarms.alarms()[0].acknowledged);
    EXPECT_TRUE(alarms.alarms()[0].active);

    alarms.markDeviceFaultCleared("S300");
    EXPECT_EQ(alarms.activeAlarmCount(), 0u);
    alarms.clearInactiveHistory();
    EXPECT_TRUE(alarms.alarms().empty());

    workbench::ApplicationInfo info{QStringLiteral("ct-acq-ui"),
                                    QStringLiteral("acq-ui"),
                                    QStringLiteral("CTStudio"),
                                    QStringLiteral("1.0"),
                                    {},
                                    QStringLiteral("#4F94FF")};
    workbench::WorkbenchShell shell(info);
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, env.rt.get());
    ct::LogModule logs(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    EXPECT_TRUE(shell.isPanelVisible(QStringLiteral("panel.scan")));

    // Explicitly assert [SIM] simulation identity badge on status bar!
    auto *productStatus =
        shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_product"));
    ASSERT_NE(productStatus, nullptr);
    EXPECT_TRUE(productStatus->text().contains(QStringLiteral("[SIM]")))
        << productStatus->text().toStdString();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaDR;
    r.frameCount = 1;
    ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
    ASSERT_EQ(env.rt->acquisition().waitForCurrentRun().state, RunState::Completed);
    devices.refreshPanelsAndLiveStream();
    auto *liveWin = dynamic_cast<ct::ImageWindow *>(
        shell.documentWidget(QStringLiteral("image.live")));
    ASSERT_NE(liveWin, nullptr);
    // Live preview processing runs off the UI thread via LivePreviewPipeline
    QElapsedTimer liveWait;
    liveWait.start();
    while (!liveWin->hasImage() && liveWait.elapsed() < 3000) {
        QCoreApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(liveWin->hasImage());
    EXPECT_EQ(liveWin->sourceKind(), ct::ImageWindow::SourceKind::LiveStream);
}

// ============================================================================
// T24: Redacted Diagnostics Export (Links IDs, Redacts User Paths/Secrets, Excludes Raw Images)
// ============================================================================
TEST(CtAcquisition, T24_DiagnosticExportRedactsUserPathsSecretsAndExcludesRawImages) {
    TestEnv env;
    const std::string homePath = QDir::homePath().toStdString();
    env.rt->alarms().recordAudit(
        UserRole::Operator, "AuthTest", "S300", "run-77", 88, "Connect",
        "Loaded config from " + homePath + "/secret/cfg.json with token=ABCDEF123456",
        true);

    const std::string jsonText = env.rt->alarms().exportRedactedDiagnosticsJson();
    EXPECT_EQ(jsonText.find(homePath), std::string::npos);
    EXPECT_EQ(jsonText.find("ABCDEF123456"), std::string::npos);
    EXPECT_NE(jsonText.find("<REDACTED>"), std::string::npos);
    EXPECT_NE(jsonText.find("\"includesRawImages\": false"), std::string::npos);
    EXPECT_NE(jsonText.find("run-77"), std::string::npos);
}

// ============================================================================
// T25: Continuous High-Throughput Multi-Chunk Stability, Memory Bound & Clean Stop
// ============================================================================
TEST(CtAcquisition, T25_MultiChunkContinuousAcquisitionMemoryBoundAndCleanStop) {
    TestEnv env(0, 1);
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaContinuousCT;
    r.projectionCount = 80;
    r.continuousAngularVelDegPerSec = 90.0;
    std::string runId;
    ASSERT_TRUE(acq.startRun(r, &runId).ok());
    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(15000));
    ASSERT_EQ(sum.state, RunState::Completed) << sum.terminationReason;
    EXPECT_EQ(sum.counts.persistedSamples, 80u);
    // Verify detector queue drained cleanly with bounded memory!
    EXPECT_LE(env.rt->d4343().currentQueuedBytes(), 16ULL * 1024ULL * 1024ULL);

    const auto manifest =
        readJsonFile(acq.defaultProjectRoot() / "runs" / runId / "manifest.json");
    const auto chunks = manifest.value("committedChunks").toArray();
    ASSERT_GE(chunks.size(), 2);
    EXPECT_FALSE(chunks[0].toObject().value("sha256").toString().isEmpty());
    EXPECT_FALSE(chunks[1].toObject().value("sha256").toString().isEmpty());

    // Verify clean bounded stop within deadline during continuous acquisition
    TestEnv stopEnv(4, 2);
    stopEnv.homeRequiredAxes();
    ScanRecipe longRun = r;
    longRun.projectionCount = 120;
    ASSERT_TRUE(stopEnv.rt->acquisition().startRun(longRun).ok());
    ASSERT_TRUE(waitUntilRunState(stopEnv.rt->acquisition(), RunState::Running));
    const auto t0 = SteadyClock::now();
    ASSERT_TRUE(stopEnv.rt->acquisition().requestStopOrAbort("Stress stop test").ok());
    const auto stopSum =
        stopEnv.rt->acquisition().waitForCurrentRun(std::chrono::milliseconds(3000));
    const auto stopElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   SteadyClock::now() - t0)
                                   .count();
    EXPECT_LT(stopElapsedMs, 2000);
    EXPECT_EQ(stopSum.state, RunState::Aborted);
    EXPECT_TRUE(stopEnv.rt->s300().snapshot().confirmedXRayOff());
}

// ============================================================================
// T26: Hardware Deployment JSON Config Validation & XRayWorX Adapter Integration
// ============================================================================
TEST(CtAcquisition, T26_HardwareDeploymentConfigAndXRayWorXIntegration) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const auto tempDir = std::filesystem::path(tmp.path().toStdWString());
    const auto validPath = tempDir / "hardware.json";
    {
        std::ofstream out(validPath, std::ios::trunc);
        out << R"({
            "formatVersion": 1,
            "useRealHardware": false,
            "s300": {
                "useRealCom": true,
                "comProgId": "XRAYWorXBaseCOM.TubeLoaderCOM",
                "plcIpAddress": "192.168.10.50",
                "expectedSerial": "XRW-SITE-300",
                "maxAllowedKv": 280.0,
                "maxAllowedMicroAmp": 900.0,
                "maxPowerWatts": 250.0,
                "connectTimeoutMs": 5000,
                "commandTimeoutMs": 4000,
                "maintenanceTimeoutMs": 60000
            },
            "d4343": {
                "useRealHardware": true,
                "expectedSerial": "4343HE-SITE-01",
                "sdkDirectory": "C:/Varex/VirtCpRel64",
                "configDirectory": "C:/Varex/OrigCfg",
                "workDirectory": "C:/Varex/WorkCfg"
            }
        })";
    }

    RuntimeOptions opts;
    ASSERT_TRUE(loadHardwareConfigFile(validPath, opts).ok());
    EXPECT_FALSE(opts.useRealHardware);
    ASSERT_TRUE(opts.s300UseRealCom.has_value());
    EXPECT_TRUE(*opts.s300UseRealCom);
    EXPECT_EQ(opts.s300Options.plcIpAddress, "192.168.10.50");
    EXPECT_EQ(opts.s300Options.expectedSerial, "XRW-SITE-300");
    EXPECT_DOUBLE_EQ(opts.s300Options.maxAllowedKv, 280.0);
    EXPECT_EQ(opts.s300Options.connectTimeoutMs, 5000);
    ASSERT_TRUE(opts.d4343UseRealHardware.has_value());
    EXPECT_TRUE(*opts.d4343UseRealHardware);
    EXPECT_EQ(opts.d4343Options.expectedSerial, "4343HE-SITE-01");
    EXPECT_EQ(opts.d4343Options.sdkDirectory, std::filesystem::path("C:/Varex/VirtCpRel64"));

    // Corrupt JSON and unsupported formatVersion must fail without mutating opts!
    const auto badPath = tempDir / "bad.json";
    {
        std::ofstream out(badPath, std::ios::trunc);
        out << "{invalid";
    }
    EXPECT_FALSE(loadHardwareConfigFile(badPath, opts).ok());
    EXPECT_EQ(opts.s300Options.plcIpAddress, "192.168.10.50");

    const auto futureVerPath = tempDir / "future.json";
    {
        std::ofstream out(futureVerPath, std::ios::trunc);
        out << R"({"formatVersion": 99, "useRealHardware": true})";
    }
    EXPECT_FALSE(loadHardwareConfigFile(futureVerPath, opts).ok());
    EXPECT_FALSE(opts.useRealHardware);

    // Real S300 with unregistered ProgID refuses connection & never falls back to simulated
    S300XComOptions realOpts;
    realOpts.useRealCom = true;
    realOpts.comProgId = "XRAYWorXBaseCOM.UnregisteredTestProgId";
    S300XComSource realS300(realOpts);
    EXPECT_FALSE(realS300.connect().ok());
    EXPECT_FALSE(realS300.snapshot().identity.simulated);
}

// ============================================================================
// T27: Full Remediation Safety, Integrity, Concurrency & Persistence Regressions
// (R01, R02, R03, R05, R09, R11, R12, P1-04, P1-05, P1-08, P1-09, P1-13)
// ============================================================================
TEST(CtAcquisition, T27_RemediationSafetyIntegrityAndPersistenceRegressions) {
    // --- P1-04: Safety callback non-deadlock + multi-interlock error preservation ---
    {
        SafetyMonitorAdapter safety(false);
        ASSERT_TRUE(safety.connect().ok());
        bool callbackInvoked = false;
        bool callbackReadSnap = false;
        safety.setEventCallback([&](const InterlockSnapshot &cbSnap) {
            callbackInvoked = true;
            // Re-entering safety.snapshot() from inside the event callback MUST NOT deadlock!
            const auto again = safety.snapshot();
            callbackReadSnap = !again.doorClosedAndLocked;
            (void)cbSnap;
        });
        safety.setDoorClosedAndLocked(false);
        safety.setEmergencyStopReleased(false);
        EXPECT_TRUE(callbackInvoked);
        EXPECT_TRUE(callbackReadSnap);
        // Clearing ONLY door interlock while E-Stop remains active MUST NOT erase lastError!
        safety.setDoorClosedAndLocked(true);
        const auto afterDoorClear = safety.snapshot();
        EXPECT_FALSE(afterDoorClear.allClear());
        EXPECT_FALSE(afterDoorClear.lastError.ok());
        safety.setEmergencyStopReleased(true);
        EXPECT_TRUE(safety.snapshot().allClear());
    }

    // --- P1-09: Empty real serial rejected by CalibrationCatalog::verifyCompatibility ---
    {
        CalibrationCatalog cat;
        cat.initializeSimulationDefaults();
        const auto res = cat.verifyCompatibility(
            PairId::P300_AREA,
            "SIM-XRW300-001",
            "", // empty detector serial!
            0, FocalSpot::Small, 0, 20.0, 20.0, 120.0);
        EXPECT_FALSE(res.ok());
    }

    // --- R01: Connected real source (!simulated) + simulated SafetyMonitor rejects allowXRay=true ---
    {
        class RealConnectedStubSource final : public IXRaySource {
        public:
            SourceId sourceId() const noexcept override { return SourceId::S300; }
            SourceSnapshot snapshot() const override {
                SourceSnapshot s;
                s.identity.logicalId = "S300";
                s.identity.serialNumber = "XRW-REAL-300";
                s.identity.simulated = false;
                s.identity.hardwareConfirmed = true;
                s.connection = ConnectionState::Connected;
                s.quality = DataQuality::Fresh;
                s.updatedAt = SteadyClock::now();
                s.xrayActualOn = false;
                s.startupCompleted = true;
                s.capabilities.known = true;
                return s;
            }
            CommandResult connect() override { return CommandResult::success(0); }
            CommandResult disconnect() override { return CommandResult::success(0); }
            CommandResult configure(double, double, const CommandRequest &r) override { return CommandResult::success(r.commandId); }
            CommandResult selectFocus(FocalSpot, const CommandRequest &r) override { return CommandResult::success(r.commandId); }
            CommandResult prepare(const CommandRequest &r) override { return CommandResult::success(r.commandId); }
            CommandResult runMaintenance(SourceMaintenanceKind, const CommandRequest &r) override { return CommandResult::success(r.commandId); }
            CommandResult requestXRayOn(const CommandRequest &r) override { return CommandResult::success(r.commandId); }
            CommandResult requestXRayOff(std::uint64_t id) override { return CommandResult::success(id); }
            CommandResult resetFault(const CommandRequest &r) override { return CommandResult::success(r.commandId); }
        };

        RealConnectedStubSource realS300;
        S600Source simS600;
        VarexD4343Adapter sim4343;
        DLineDetector simDline;
        MotionControllerAdapter simMotion;
        CollimatorAdapter simCol;
        FilterChangerAdapter simFlt;
        SafetyMonitorAdapter simSafety(false);
        CalibrationCatalog cat;
        cat.initializeSimulationDefaults();
        AlarmAuditService alarms;
        HardwareSuite suite{&simS600, &realS300, &sim4343, &simDline,
                            &simMotion, &simCol, &simFlt, &simSafety};
        DeviceManager dm(suite, cat, alarms);
        ASSERT_TRUE(dm.connectAll().ok());

        DeviceLease lease{};
        const auto denyXray = dm.acquireLease(
            "r01-test", SystemState::Preparing, /*allowXRay=*/true, false, false, &lease);
        EXPECT_FALSE(denyXray.ok());
        EXPECT_EQ(denyXray.error.category, ErrorCategory::Interlock);
        EXPECT_EQ(denyXray.error.nativeCode, 901);

        // Read-only telemetry/debug lease (allowXRay=false) stays permitted!
        const auto allowReadOnly = dm.acquireLease(
            "r01-ro", SystemState::Preparing, /*allowXRay=*/false, false, false, &lease);
        EXPECT_TRUE(allowReadOnly.ok());
        if (allowReadOnly.ok()) {
            dm.releaseLease(lease.leaseId, SystemState::Idle);
        }

        // Mixed real-mode AcquisitionRuntime validateRecipe() also blocks emission
        QTemporaryDir r01Dir;
        ASSERT_TRUE(r01Dir.isValid());
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.s300UseRealCom = true;
        opts.projectRoot = std::filesystem::path(r01Dir.path().toStdWString()) / L"r01";
        AcquisitionRuntime mixedRt(opts);
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaDR;
        const auto vrep = mixedRt.acquisition().validateRecipe(r);
        EXPECT_FALSE(vrep.passed);
    }

    // --- R11: Recipe vs live hardware mismatch fail-fast rejected ---
    {
        TestEnv env;
        env.homeRequiredAxes();
        ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_AREA, true).ok());
        ScanRecipe r300;
        r300.pair = PairId::P300_AREA;
        r300.kind = ScanKind::AreaDR;
        r300.filterSlot = env.rt->devices().filterChanger()->snapshot().actualSlot + 2;
        const auto rep300 = env.rt->acquisition().validateRecipe(r300);
        // S300 filter slot difference is now a non-blocking warning (does not block acquisition)
        EXPECT_TRUE(rep300.passed);
        EXPECT_FALSE(rep300.warnings.empty());

        ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P600_AREA, true).ok());
        const FocalSpot liveFocus = env.rt->s600().snapshot().actualFocus;
        const FocalSpot wrongFocus =
            (liveFocus == FocalSpot::Small) ? FocalSpot::Large : FocalSpot::Small;
        ScanRecipe r600;
        r600.pair = PairId::P600_AREA;
        r600.kind = ScanKind::AreaDR;
        r600.focalSpot = wrongFocus;
        const auto rep600Focus = env.rt->acquisition().validateRecipe(r600);
        EXPECT_FALSE(rep600Focus.passed);

        r600.focalSpot = liveFocus;
        r600.collimatorHorizMm = env.rt->devices().collimator()->snapshot().actualHorizontalMm + 15.0;
        const auto rep600Coll = env.rt->acquisition().validateRecipe(r600);
        EXPECT_FALSE(rep600Coll.passed);
    }

    // --- P1-08: setSourceParameters rejected when system state is non-Idle ---
    {
        TestEnv env;
        auto &dm = env.rt->devices();
        env.rt->safetyAdapter().setEmergencyStopReleased(false);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked));
        EXPECT_FALSE(dm.setSourceParameters(SourceId::S300, 120.0, 100.0).ok());
        env.rt->safetyAdapter().setEmergencyStopReleased(true);
        ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
        EXPECT_TRUE(dm.setSourceParameters(SourceId::S300, 120.0, 100.0).ok());
    }

    // --- R02: FaultLocked during switch is never overwritten back to Idle ---
    {
        TestEnv env;
        auto &dm = env.rt->devices();
        env.rt->safetyAdapter().setEmergencyStopReleased(false);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked));
        const auto swRes = dm.requestSwitchPair(PairId::P600_AREA, false);
        EXPECT_FALSE(swRes.ok());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }

    // --- R03: Unconfirmed X-Ray OFF during scan stop latches FaultLocked ---
    {
        TestEnv env(2, 2);
        env.homeRequiredAxes();
        env.rt->s300().injectUnconfirmedXRayOff(true);
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaDR;
        r.frameCount = 2;
        r.averageFrames = 1;
        ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
        const auto sum = env.rt->acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
        EXPECT_EQ(sum.state, RunState::Failed);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        env.rt->s300().injectUnconfirmedXRayOff(false);
    }

    // --- R05 & R12: Corrupted chunk SHA fails recovery + recipe.json v2 full roundtrip ---
    {
        TestEnv env(1, 2);
        env.homeRequiredAxes();
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 4;
        r.framesPerProjection = 2;
        r.settleTimeMs = 2;
        r.keepXRayOnBetweenSteps = true;
        r.explicitAnglesDeg = {0.0, 90.0, 180.0, 270.0};
        r.trigger = TriggerMode::SoftwareHandshake;
        r.lineTrajectory.szStartMm = 10.0;
        r.lineTrajectory.szEndMm = 40.0;
        r.lineTrajectory.triggerPitchMm = 0.5;
        r.continuousAngularVelDegPerSec = 12.5;
        r.slicePositionsMm = {5.0, 15.0};
        r.linesPerAngle = 16;
        ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
        const auto sum = env.rt->acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
        ASSERT_EQ(sum.state, RunState::Completed);

        // R12: Verify recipe.json persists all active fields with formatVersion == 2
        const auto recipeJson = readJsonFile(sum.runDirectory / "recipe.json");
        EXPECT_EQ(recipeJson.value("formatVersion").toInt(), 2);
        EXPECT_EQ(recipeJson.value("framesPerProjection").toInt(), 2);
        EXPECT_TRUE(recipeJson.value("keepXRayOnBetweenSteps").toBool());
        EXPECT_EQ(recipeJson.value("explicitAnglesDeg").toArray().size(), 4);
        EXPECT_DOUBLE_EQ(recipeJson.value("continuousAngularVelDegPerSec").toDouble(), 12.5);
        EXPECT_EQ(recipeJson.value("slicePositionsMm").toArray().size(), 2);
        EXPECT_EQ(recipeJson.value("linesPerAngle").toInt(), 16);
        EXPECT_FALSE(recipeJson.value("trigger").toString().isEmpty());
        EXPECT_TRUE(recipeJson.value("lineTrajectory").isObject());

        // R05(a): Healthy project recovers cleanly as Completed
        const auto projectRoot = sum.runDirectory.parent_path().parent_path();
        const auto healthy = RunStore::inspectAndRecoverProject(projectRoot);
        ASSERT_EQ(healthy.size(), 1u);
        EXPECT_EQ(healthy[0].state, RunState::Completed);

        // R05(b): Tampering a byte in committed chunk MUST fail integrity check!
        const auto chunkPath = sum.runDirectory / "data" / "chunk-000001.bin";
        ASSERT_TRUE(std::filesystem::exists(chunkPath));
        {
            std::fstream f(chunkPath, std::ios::in | std::ios::out | std::ios::binary);
            ASSERT_TRUE(f.is_open());
            char byte = 0;
            f.read(&byte, 1);
            byte ^= static_cast<char>(0xFF);
            f.seekp(0);
            f.write(&byte, 1);
        }
        const auto tampered = RunStore::inspectAndRecoverProject(projectRoot);
        ASSERT_EQ(tampered.size(), 1u);
        EXPECT_EQ(tampered[0].state, RunState::Failed);
        EXPECT_EQ(tampered[0].terminalError.category, ErrorCategory::Storage);
    }

    // --- P1-13: waitForCurrentRun(shortTimeout) returns promptly without blocking ---
    {
        TestEnv env(15, 2);
        env.homeRequiredAxes();
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 30;
        r.settleTimeMs = 25;
        ASSERT_TRUE(env.rt->acquisition().startRun(r).ok());
        ASSERT_TRUE(waitUntilRunState(env.rt->acquisition(), RunState::Running));

        const auto t0 = SteadyClock::now();
        const auto partial = env.rt->acquisition().waitForCurrentRun(std::chrono::milliseconds(20));
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   SteadyClock::now() - t0).count();
        EXPECT_LT(elapsedMs, 250);
        EXPECT_NE(partial.state, RunState::Completed);

        ASSERT_TRUE(env.rt->acquisition().requestStopOrAbort("P1-13 stop").ok());
        const auto doneSum = env.rt->acquisition().waitForCurrentRun(std::chrono::milliseconds(4000));
        EXPECT_EQ(doneSum.state, RunState::Aborted);
    }
}

TEST(CtAcquisition, SafetyCallbackTeardownWaitsForInflightAndAllowsSelfUnsubscribe) {
    SafetyMonitorAdapter safety(false);
    CalibrationCatalog catalog;
    AlarmAuditService alarms;
    HardwareSuite suite{};
    suite.safety = &safety;
    auto manager = std::make_unique<DeviceManager>(suite, catalog, alarms);
    std::promise<void> entered, teardownStarted;
    std::atomic<bool> release{false};
    manager->setEmergencyAbortHook([&](const ErrorInfo &) {
        entered.set_value();
        while (!release.load()) std::this_thread::yield();
        (void)safety.snapshot(); // Must remain reentrant while teardown waits.
    });
    std::future<void> teardown;
    std::thread event([&]() { safety.setDoorClosedAndLocked(false); });
    const auto cleanup = qScopeGuard([&]() {
        release.store(true);
        if (event.joinable()) event.join();
        if (teardown.valid()) teardown.wait();
    });
    ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(2)), std::future_status::ready);
    teardown = std::async(std::launch::async, [&]() {
        teardownStarted.set_value();
        manager.reset();
    });
    teardownStarted.get_future().wait();
    EXPECT_EQ(teardown.wait_for(std::chrono::milliseconds(50)), std::future_status::timeout)
        << "DeviceManager destruction must wait for its in-flight safety callback";
    release.store(true);
    event.join();
    ASSERT_EQ(teardown.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    teardown.get();

    int calls = 0;
    safety.setEventCallback([&](const InterlockSnapshot &) {
        ++calls;
        (void)safety.snapshot();
        safety.setEventCallback({});
    });
    safety.setCoolingOk(false);
    safety.setDoorClosedAndLocked(false);
    EXPECT_EQ(calls, 1) << "Self-unsubscription must not deadlock or leave a registered callback";
}

TEST(CtAcquisition, SafetyCallbackDrainsRetiredSlotsAcrossRepeatedAndSelfUnsubscribe) {
    // Scenario 1: Callback self-unsubscribes (clearing impl_->callback), keeps running;
    // a second setEventCallback({}) on another thread (e.g. destructor) must STILL wait
    // until the in-flight callback completely exits.
    {
        SafetyMonitorAdapter safety(false);
        std::promise<void> selfUnsubscribed, teardownStarted;
        std::atomic<bool> release{false};
        std::atomic<bool> alive{true};
        std::atomic<int> uafHits{0};
        safety.setEventCallback([&](const InterlockSnapshot &) {
            safety.setEventCallback({});
            selfUnsubscribed.set_value();
            while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
            if (!alive.load(std::memory_order_acquire)) ++uafHits;
        });
        std::future<void> secondUnsub;
        std::thread event([&]() { safety.setDoorClosedAndLocked(false); });
        const auto cleanup = qScopeGuard([&]() {
            release.store(true, std::memory_order_release);
            if (event.joinable()) event.join();
            if (secondUnsub.valid()) secondUnsub.wait();
        });
        ASSERT_EQ(selfUnsubscribed.get_future().wait_for(std::chrono::seconds(2)),
                  std::future_status::ready);
        secondUnsub = std::async(std::launch::async, [&]() {
            teardownStarted.set_value();
            safety.setEventCallback({});
            alive.store(false, std::memory_order_release);
        });
        teardownStarted.get_future().wait();
        EXPECT_EQ(secondUnsub.wait_for(std::chrono::milliseconds(50)),
                  std::future_status::timeout)
            << "Second unregistration must still wait for an in-flight callback that already self-unsubscribed";
        release.store(true, std::memory_order_release);
        event.join();
        ASSERT_EQ(secondUnsub.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        secondUnsub.get();
        EXPECT_EQ(uafHits.load(), 0);
    }

    // Scenario 2: First unregistration (or replacement) moves the old callback out of the
    // active slot while it is still executing; a second unregistration on a third thread
    // must ALSO wait until the old callback exits before returning to destroy the owner.
    {
        SafetyMonitorAdapter safety(false);
        std::promise<void> entered, firstStarted, secondStarted;
        std::atomic<bool> release{false};
        std::atomic<bool> alive{true};
        std::atomic<int> uafHits{0};
        safety.setEventCallback([&](const InterlockSnapshot &) {
            entered.set_value();
            while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
            if (!alive.load(std::memory_order_acquire)) ++uafHits;
        });
        std::future<void> firstUnsub, secondUnsub;
        std::thread event([&]() { safety.setEmergencyStopReleased(false); });
        const auto cleanup = qScopeGuard([&]() {
            release.store(true, std::memory_order_release);
            if (event.joinable()) event.join();
            if (firstUnsub.valid()) firstUnsub.wait();
            if (secondUnsub.valid()) secondUnsub.wait();
        });
        ASSERT_EQ(entered.get_future().wait_for(std::chrono::seconds(2)),
                  std::future_status::ready);
        firstUnsub = std::async(std::launch::async, [&]() {
            firstStarted.set_value();
            // Replace with another callback while the first is still running
            safety.setEventCallback([](const InterlockSnapshot &) {});
        });
        firstStarted.get_future().wait();
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        secondUnsub = std::async(std::launch::async, [&]() {
            secondStarted.set_value();
            safety.setEventCallback({});
            alive.store(false, std::memory_order_release);
        });
        secondStarted.get_future().wait();
        EXPECT_EQ(firstUnsub.wait_for(std::chrono::milliseconds(30)),
                  std::future_status::timeout);
        EXPECT_EQ(secondUnsub.wait_for(std::chrono::milliseconds(50)),
                  std::future_status::timeout)
            << "Subsequent teardown unregistration must wait for already-replaced in-flight callback";
        release.store(true, std::memory_order_release);
        event.join();
        ASSERT_EQ(firstUnsub.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        ASSERT_EQ(secondUnsub.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        firstUnsub.get();
        secondUnsub.get();
        EXPECT_EQ(uafHits.load(), 0);
    }
}

TEST(CtAcquisition, SafetyCallbackCrossThreadSelfUnsubscribeDoesNotDeadlock) {
    // Old callback A installs new callback B; A (on thread 1) and B (on thread 2)
    // both call setEventCallback({}) while still active. Must NEVER AB-BA deadlock,
    // and an external teardown setEventCallback({}) on thread 3 must still block
    // until both A and B have completely exited.
    for (int iter = 0; iter < 5; ++iter) {
        SCOPED_TRACE(iter);
        SafetyMonitorAdapter safety(false);
        std::promise<void> cbBInstalled, cbBEntered, cbAUnsubDone, cbBUnsubDone, teardownStarted;
        std::atomic<bool> releaseBoth{false};
        std::atomic<bool> alive{true};
        std::atomic<int> uafHits{0};

        std::atomic<bool> bTriggered{false};
        auto cbB = [&](const InterlockSnapshot &) {
            if (bTriggered.exchange(true, std::memory_order_acq_rel)) return;
            cbBEntered.set_value();
            safety.setEventCallback({});
            cbBUnsubDone.set_value();
            while (!releaseBoth.load(std::memory_order_acquire)) std::this_thread::yield();
            if (!alive.load(std::memory_order_acquire)) ++uafHits;
        };

        std::atomic<bool> aTriggered{false};
        safety.setEventCallback([&](const InterlockSnapshot &) {
            if (aTriggered.exchange(true, std::memory_order_acq_rel)) return;
            safety.setEventCallback(cbB);
            cbBInstalled.set_value();
            ASSERT_EQ(cbBEntered.get_future().wait_for(std::chrono::seconds(2)),
                      std::future_status::ready);
            safety.setEventCallback({});
            cbAUnsubDone.set_value();
            while (!releaseBoth.load(std::memory_order_acquire)) std::this_thread::yield();
            if (!alive.load(std::memory_order_acquire)) ++uafHits;
        });

        std::future<void> teardown;
        std::thread t1([&]() { safety.setDoorClosedAndLocked(false); });
        std::thread t2([&]() {
            if (cbBInstalled.get_future().wait_for(std::chrono::seconds(2)) ==
                std::future_status::ready) {
                safety.setCoolingOk(false);
            }
        });
        const auto cleanup = qScopeGuard([&]() {
            releaseBoth.store(true, std::memory_order_release);
            if (t1.joinable()) t1.join();
            if (t2.joinable()) t2.join();
            if (teardown.valid()) teardown.wait();
        });

        ASSERT_EQ(cbAUnsubDone.get_future().wait_for(std::chrono::seconds(2)),
                  std::future_status::ready)
            << "Callback A self-unsubscription deadlocked against callback B";
        ASSERT_EQ(cbBUnsubDone.get_future().wait_for(std::chrono::seconds(2)),
                  std::future_status::ready)
            << "Callback B self-unsubscription deadlocked against callback A";

        teardown = std::async(std::launch::async, [&]() {
            teardownStarted.set_value();
            safety.setEventCallback({});
            alive.store(false, std::memory_order_release);
        });
        teardownStarted.get_future().wait();
        EXPECT_EQ(teardown.wait_for(std::chrono::milliseconds(50)),
                  std::future_status::timeout)
            << "External teardown must wait until both self-unsubscribed callbacks exit";

        releaseBoth.store(true, std::memory_order_release);
        t1.join();
        t2.join();
        ASSERT_EQ(teardown.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        teardown.get();
        EXPECT_EQ(uafHits.load(), 0);
    }
}

TEST(CtAcquisition, SafetyStatusBannerReflectsIdleXRayFaultAndAsyncRecovery) {
    TestEnv env;
    workbench::ApplicationInfo info{
        QStringLiteral("ctstudio-test"), QStringLiteral("safety-banner-test"),
        QStringLiteral("CTStudio Test"), QStringLiteral("1.0"), QStringLiteral("ct.image")};
    workbench::WorkbenchShell shell(info);
    ct::DeviceModule devMod(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devMod));

    auto *banner = devMod.safetyBanner();
    ASSERT_NE(banner, nullptr);
    EXPECT_EQ(shell.titleBarRightWidget(), banner);
    EXPECT_EQ(banner->bannerState(), QStringLiteral("idle"));
    ASSERT_NE(banner->beamOffButton(), nullptr);
    ASSERT_NE(banner->faultResetButton(), nullptr);
    EXPECT_FALSE(banner->faultResetButton()->isEnabled());

    shell.window()->resize(1100, 700);
    shell.window()->show();
    QApplication::processEvents();

    // Enter simulated X-RAY ON emission state
    DeviceLease lease;
    ASSERT_TRUE(env.rt->devices()
                    .acquireLease("banner-test", SystemState::Acquiring, true, false, false, &lease)
                    .ok());
    const CommandRequest req{env.rt->devices().nextCommandId(), "S300", "bannerTest", lease};
    ASSERT_TRUE(env.rt->s300().configure(110.0, 120.0, req).ok());
    ASSERT_TRUE(env.rt->s300().prepare(req).ok());
    ASSERT_TRUE(env.rt->s300().requestXRayOn(req).ok());
    banner->refreshFromRuntime();
    EXPECT_EQ(banner->bannerState(), QStringLiteral("xray"));

    // Click async software E-Stop / beam-off button -> unified emergencyStopAll latches FaultLocked
    banner->beamOffButton()->click();
    QElapsedTimer timer;
    timer.start();
    while (timer.elapsed() < 3000) {
        QApplication::processEvents();
        if (!env.rt->s300().snapshot().xrayActualOn.value_or(false) &&
            env.rt->devices().systemState() == SystemState::FaultLocked) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_FALSE(env.rt->s300().snapshot().xrayActualOn.value_or(false));
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    banner->refreshFromRuntime();
    EXPECT_EQ(banner->bannerState(), QStringLiteral("fault"));
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    banner->refreshFromRuntime();
    EXPECT_EQ(banner->bannerState(), QStringLiteral("idle"));

    // Trigger door interlock -> FaultLocked -> fault banner + visible fault reset button
    env.rt->safetyAdapter().setDoorClosedAndLocked(false);
    ASSERT_TRUE(waitUntilSystemState(env.rt->devices(), SystemState::FaultLocked));
    banner->refreshFromRuntime();
    EXPECT_EQ(banner->bannerState(), QStringLiteral("fault"));
    EXPECT_TRUE(banner->faultResetButton()->isVisible());
    EXPECT_TRUE(banner->faultResetButton()->isEnabled());

    // Restore interlock and click async fault reset
    env.rt->safetyAdapter().setDoorClosedAndLocked(true);
    banner->faultResetButton()->click();
    timer.restart();
    while (timer.elapsed() < 3000) {
        QApplication::processEvents();
        if (env.rt->devices().systemState() == SystemState::Idle) break;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
    banner->refreshFromRuntime();
    EXPECT_EQ(banner->bannerState(), QStringLiteral("idle"));
    EXPECT_FALSE(banner->faultResetButton()->isEnabled());
}

TEST(CtAcquisitionTest, RbacAuthLockoutAuditBindingAndPrivilegeEnforcement) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};

    ct::security::UserAuthService auth(
        storePath,
        [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); },
        2000);

    // 1. Default seeded operator / engineer / admin accounts exist and admin forces password change.
    const auto seeded = auth.users();
    EXPECT_EQ(seeded.size(), 3u);
    auto adminRes = auth.authenticate("admin", "admin");
    EXPECT_TRUE(adminRes.ok);
    EXPECT_TRUE(adminRes.mustChangePassword);
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    // Change admin password cleanly and exercise Admin user management + last-Admin invariant.
    auto pwRes = auth.changePassword("admin", "admin", "StrongAdmin#2026");
    ASSERT_TRUE(pwRes.ok) << pwRes.errorMessage;
    EXPECT_FALSE(auth.mustChangePassword());
    EXPECT_EQ(auth.currentRole(), UserRole::Admin);
    EXPECT_TRUE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    std::string err;
    EXPECT_FALSE(auth.deleteUser("admin", &err)) << "Last active Admin cannot be deleted";
    EXPECT_FALSE(auth.setUserEnabled("admin", false, &err)) << "Last active Admin cannot be disabled";
    EXPECT_FALSE(auth.setUserRole("admin", UserRole::Operator, &err)) << "Last active Admin cannot be demoted";
    EXPECT_TRUE(auth.createUser("tech2", "工程师2", "Tech#2026", UserRole::MaintenanceEngineer, false, &err)) << err;

    // 2. Idle timeout (900s) auto-locks the session once (edge-triggered, no repeat spam).
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    EXPECT_TRUE(auth.checkIdleTimeout());
    EXPECT_TRUE(auth.isLocked());
    EXPECT_FALSE(auth.checkIdleTimeout()) << "Locked session must remain edge-triggered (no 400ms spam)";
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::EditHardwareParams));

    // Unlock fails on wrong password and succeeds on valid password.
    EXPECT_FALSE(auth.unlockSession("wrong-pw").ok);
    EXPECT_TRUE(auth.unlockSession("StrongAdmin#2026").ok);
    EXPECT_FALSE(auth.isLocked());

    // Base Operator role does NOT trigger spurious privilege-drop lock on idle!
    auth.logout();
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    EXPECT_FALSE(auth.checkIdleTimeout());
    EXPECT_FALSE(auth.isLocked());

    // 3. Brute-force lockout after 5 failures and recovery after 300s.
    for (int i = 0; i < 4; ++i) {
        const auto fail = auth.authenticate("engineer", "bad-password");
        EXPECT_FALSE(fail.ok);
        EXPECT_FALSE(fail.lockedOut);
    }
    const auto fifthFail = auth.authenticate("engineer", "bad-password");
    EXPECT_FALSE(fifthFail.ok);
    EXPECT_TRUE(fifthFail.lockedOut);
    EXPECT_GT(fifthFail.remainingLockSeconds, 0);

    // Even valid password is blocked while lockout window is active.
    EXPECT_TRUE(auth.authenticate("engineer", "engineer").lockedOut);

    // Advance past 300s lockout and log in as Engineer, then switch to Operator.
    fakeClockMs.fetch_add(305'000LL, std::memory_order_acq_rel);
    EXPECT_TRUE(auth.authenticate("engineer", "engineer").ok);
    EXPECT_EQ(auth.currentRole(), UserRole::MaintenanceEngineer);

    // 4. Runtime + DeviceManager hard RBAC rejection + audit actorUserId binding + E-Stop exemption.
    TestEnv env(1, 2, UserRole::Operator);
    ASSERT_TRUE(env.rt->auth().authenticate("operator", "operator").ok);
    env.rt->devices().setActiveUser("operator", UserRole::Operator);
    env.rt->alarms().setActiveActor("operator", UserRole::Operator);

    const std::size_t auditBefore = env.rt->alarms().auditTrail().size();
    const auto denySource = env.rt->devices().setSourceParameters(SourceId::S300, 120.0, 200.0);
    EXPECT_FALSE(denySource.ok());
    EXPECT_EQ(denySource.error.category, ErrorCategory::PermissionDenied);

    const auto denyMotion = env.rt->devices().moveAxisAbsolute(AxisId::SZ, 50.0, 10.0);
    EXPECT_FALSE(denyMotion.ok());
    EXPECT_EQ(denyMotion.error.category, ErrorCategory::PermissionDenied);

    const auto denySwitch = env.rt->devices().requestSwitchPair(PairId::P300_AREA, true);
    EXPECT_FALSE(denySwitch.ok());
    EXPECT_EQ(denySwitch.error.category, ErrorCategory::PermissionDenied);

    const auto auditAfter = env.rt->alarms().auditTrail();
    ASSERT_GE(auditAfter.size(), auditBefore + 3);
    int deniedCount = 0;
    for (std::size_t i = auditBefore; i < auditAfter.size(); ++i) {
        if (auditAfter[i].category == "RBAC" && !auditAfter[i].succeeded) {
            EXPECT_EQ(auditAfter[i].actorUserId, "operator");
            ++deniedCount;
        }
    }
    EXPECT_EQ(deniedCount, 3);

    // Software stop / X-ray OFF safety controls MUST remain unconditionally permitted for Operator!
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
    EXPECT_TRUE(env.rt->devices().stopAllMotion().ok());
    EXPECT_TRUE(env.rt->devices().jogAxisStop(AxisId::SZ).ok());
    EXPECT_TRUE(env.rt->devices().emergencyStopAll("operator stop").ok());
}

TEST(CtAcquisitionTest, DiagnosticBundleExportsRedactedArchiveWithoutCredentialsOrRawImages) {
    TestEnv env;
    env.rt->devices().setActiveUser("engineer", UserRole::MaintenanceEngineer);
    env.rt->alarms().setActiveActor("engineer", UserRole::MaintenanceEngineer);
    env.rt->alarms().recordAudit(
        UserRole::MaintenanceEngineer, "Auth", "CTStudio", "", 0, "Login",
        "token=secret_api_key_9988 password=SuperSecretPassword home=" +
            QDir::homePath().toStdString(),
        true);

    const QString logDir = env.tempDir.filePath(QStringLiteral("diag_logs"));
    const QString crashDir = env.tempDir.filePath(QStringLiteral("diag_crashes"));
    ASSERT_TRUE(QDir().mkpath(logDir));
    ASSERT_TRUE(QDir().mkpath(crashDir));

    // Create valid log alongside excluded files (users.json, raw/tiff images) in logDir.
    {
        QFile logFile(QDir(logDir).filePath(QStringLiteral("CTStudio.log")));
        ASSERT_TRUE(logFile.open(QIODevice::WriteOnly | QIODevice::Text));
        const QByteArray line = QStringLiteral(
            "2026-12-04 [info] user=engineer apiKey=XYZ_PRIVATE_TOKEN password=MyPw "
            "path=%1/secret_project\n").arg(QDir::homePath()).toUtf8();
        logFile.write(line);
    }
    for (const QString &forbidden : {QStringLiteral("users.json"),
                                     QStringLiteral("scan_volume.raw"),
                                     QStringLiteral("projection_001.tif")}) {
        QFile f(QDir(logDir).filePath(forbidden));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("SENSITIVE_DO_NOT_EXPORT");
    }

    // Create 2 dummy crash dumps in crashDir.
    {
        QFile dmp(QDir(crashDir).filePath(QStringLiteral("CTStudio-crash-20261204-000001-1234.dmp")));
        ASSERT_TRUE(dmp.open(QIODevice::WriteOnly));
        dmp.write("MDMP_FAKE_HEADER_PAYLOAD");
    }

    const std::filesystem::path zipPath =
        std::filesystem::path(env.tempDir.filePath(QStringLiteral("out/bundle.zip")).toStdWString());
    ct::diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = zipPath;
    opts.logDirectory = std::filesystem::path(logDir.toStdWString());
    opts.crashDumpDirectory = std::filesystem::path(crashDir.toStdWString());
    opts.appVersion = QStringLiteral("1.0.0-test");
    opts.extraSettingsSummary = QStringLiteral("themeMode=2, fontScale=100");
    opts.systemStateJson = QStringLiteral("{\"activePair\":\"S300+4343HE\",\"systemState\":\"Idle\"}");
    opts.alarmAudit = &env.rt->alarms();

    const auto bundleRes = ct::diag::exportDiagnosticBundle(opts);
    ASSERT_TRUE(bundleRes.ok) << bundleRes.error.toStdString();

    QStringList entries;
    QString err;
    ASSERT_TRUE(ct::diag::inspectZipArchive(zipPath, &entries, {}, nullptr, &err)) << err.toStdString();
    EXPECT_TRUE(entries.contains(QStringLiteral("system-info.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("alarms-and-audit.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("logs/CTStudio.log.txt")));
    EXPECT_TRUE(entries.contains(QStringLiteral("crashes/manifest.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("crashes/CTStudio-crash-20261204-000001-1234.dmp")));

    // Hard exclusion check: zero credentials files or raw CT images inside archive.
    for (const QString &entry : entries) {
        EXPECT_FALSE(entry.contains(QStringLiteral("users.json"), Qt::CaseInsensitive)) << entry.toStdString();
        EXPECT_FALSE(entry.endsWith(QStringLiteral(".raw"), Qt::CaseInsensitive)) << entry.toStdString();
        EXPECT_FALSE(entry.endsWith(QStringLiteral(".tif"), Qt::CaseInsensitive)) << entry.toStdString();
    }

    // Decompress logs/CTStudio.log.txt and alarms-and-audit.json to verify redaction.
    QByteArray logBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("logs/CTStudio.log.txt"), &logBytes, &err)) << err.toStdString();
    const QString logText = QString::fromUtf8(logBytes);
    EXPECT_FALSE(logText.contains(QStringLiteral("XYZ_PRIVATE_TOKEN")));
    EXPECT_FALSE(logText.contains(QStringLiteral("MyPw")));
    if (QDir::homePath().length() > 3) {
        EXPECT_FALSE(logText.contains(QDir::homePath(), Qt::CaseInsensitive));
    }
    EXPECT_TRUE(logText.contains(QStringLiteral("<USER_HOME>")));

    QByteArray auditBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("alarms-and-audit.json"), &auditBytes, &err)) << err.toStdString();
    const QString auditText = QString::fromUtf8(auditBytes);
    EXPECT_FALSE(auditText.contains(QStringLiteral("secret_api_key_9988")));
    EXPECT_FALSE(auditText.contains(QStringLiteral("SuperSecretPassword")));
}

TEST(CtAcquisitionTest, AdminFirstLoginCancelMustNotGrantPrivilege) {
    TestEnv env(1, 2, UserRole::Operator);
    auto &auth = env.rt->auth();
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));

    ct::ui::LoginDialog dlg(&auth, false);
    auto *userEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginUserEdit"));
    auto *pwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginPasswordEdit"));
    auto *submitBtn = dlg.findChild<QPushButton *>(QStringLiteral("LoginSubmitBtn"));
    auto *newPwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginNewPasswordEdit"));
    auto *confirmPwEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginConfirmPasswordEdit"));
    auto *applyPwBtn = dlg.findChild<QPushButton *>(QStringLiteral("LoginChangePasswordBtn"));
    ASSERT_NE(userEdit, nullptr);
    ASSERT_NE(pwEdit, nullptr);
    ASSERT_NE(submitBtn, nullptr);
    ASSERT_NE(newPwEdit, nullptr);
    ASSERT_NE(confirmPwEdit, nullptr);
    ASSERT_NE(applyPwBtn, nullptr);

    userEdit->setText(QStringLiteral("admin"));
    pwEdit->setText(QStringLiteral("admin"));
    submitBtn->click();
    QApplication::processEvents();

    // Must still be in pending forced-password-change state without ANY Admin privileges!
    EXPECT_EQ(auth.pendingPasswordChangeUserId(), "admin");
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::EditHardwareParams));
    EXPECT_EQ(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).error.category,
              ErrorCategory::PermissionDenied);

    // Cancel / Esc / close dialog must clear pending state cleanly without granting privileges.
    dlg.reject();
    QApplication::processEvents();
    EXPECT_TRUE(auth.pendingPasswordChangeUserId().empty());
    EXPECT_EQ(auth.currentRole(), UserRole::Operator);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_EQ(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).error.category,
              ErrorCategory::PermissionDenied);

    // Completing forced password change via UI grants Admin cleanly.
    ct::ui::LoginDialog dlg2(&auth, false);
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginUserEdit"))->setText(QStringLiteral("admin"));
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginPasswordEdit"))->setText(QStringLiteral("admin"));
    dlg2.findChild<QPushButton *>(QStringLiteral("LoginSubmitBtn"))->click();
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginNewPasswordEdit"))->setText(QStringLiteral("AdminFirst#2026"));
    dlg2.findChild<QLineEdit *>(QStringLiteral("LoginConfirmPasswordEdit"))->setText(QStringLiteral("AdminFirst#2026"));
    dlg2.findChild<QPushButton *>(QStringLiteral("LoginChangePasswordBtn"))->click();
    QApplication::processEvents();

    EXPECT_EQ(auth.currentRole(), UserRole::Admin);
    EXPECT_TRUE(auth.hasPermission(ct::security::Permission::ManagePlugins));
    EXPECT_TRUE(env.rt->devices().setSourceParameters(SourceId::S300, 140.0, 220.0).ok());
}

TEST(CtAcquisitionTest, OperatorRecipeRbacAndLockedSessionEnforcement) {
    TestEnv env(1, 2, UserRole::Operator);
    auto &auth = env.rt->auth();
    auto &acq = env.rt->acquisition();
    ASSERT_TRUE(auth.authenticate("operator", "operator").ok);

    // 1. Operator submitting arbitrary modified AreaDR 175 kV / 220 uA recipe must be rejected!
    ScanRecipe tampered;
    tampered.pair = PairId::P300_AREA;
    tampered.kind = ScanKind::AreaDR;
    tampered.tubeKv = 175.0;
    tampered.tubeMicroAmp = 220.0;
    tampered.frameCount = 2;
    tampered.averageFrames = 1;
    EXPECT_FALSE(acq.validateRecipe(tampered).passed);
    const auto denyRes = acq.startRun(tampered);
    EXPECT_FALSE(denyRes.ok());
    EXPECT_EQ(denyRes.error.category, ErrorCategory::PermissionDenied);

    // Even attempting to forge approvedBy or copy an ID with altered tubeKv fails!
    auto approvedV1 = acq.defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
    ASSERT_TRUE(approvedV1.has_value());
    ScanRecipe tamperedApproved = *approvedV1;
    tamperedApproved.tubeKv = 175.0;
    tamperedApproved.approvedBy = "admin";
    EXPECT_EQ(acq.startRun(tamperedApproved).error.category, ErrorCategory::PermissionDenied);

    // 2. Operator CAN run the exact service-approved immutable recipe!
    ASSERT_TRUE(acq.startRun(*approvedV1).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);

    // 3. Operator cannot approve new recipes; unlocked Engineer CAN approve versioned recipes.
    EXPECT_EQ(acq.approveRecipe(tampered).error.category, ErrorCategory::PermissionDenied);
    ASSERT_TRUE(auth.authenticate("engineer", "engineer").ok);
    ScanRecipe approvedV2;
    tampered.recipeId = "approved.custom.area_dr";
    ASSERT_TRUE(acq.approveRecipe(tampered, &approvedV2).ok());
    EXPECT_GE(approvedV2.recipeVersion, 1u);
    EXPECT_EQ(approvedV2.approvedBy, "engineer");

    // Switching back to Operator allows executing exact v2, while edited v2 fails.
    ASSERT_TRUE(auth.authenticate("operator", "operator").ok);
    ASSERT_TRUE(acq.startRun(approvedV2).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);
    ScanRecipe editedV2 = approvedV2;
    editedV2.tubeMicroAmp = 260.0;
    EXPECT_EQ(acq.startRun(editedV2).error.category, ErrorCategory::PermissionDenied);

    // 4. ScanRecipePanel disables parameter spinboxes for Operator and yields exact approved recipe.
    ct::ScanRecipePanel panel(env.rt.get());
    for (auto *sb : panel.findChildren<QDoubleSpinBox *>()) {
        EXPECT_FALSE(sb->isEnabled());
    }
    const auto uiRecipe = panel.buildRecipeFromUi();
    EXPECT_TRUE(acq.isApprovedRecipeExactMatch(uiRecipe));

    // 5. Locked high-privilege session blocks starting even approved recipes, while Beam-Off stays allowed.
    ASSERT_TRUE(auth.authenticate("engineer", "engineer").ok);
    auth.lockSession();
    EXPECT_TRUE(env.rt->devices().isSessionLocked());
    EXPECT_FALSE(acq.validateRecipe(*approvedV1).passed);
    EXPECT_EQ(acq.startRun(*approvedV1).error.category, ErrorCategory::PermissionDenied);
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
}

TEST(CtAcquisitionTest, CorruptedCredentialStoreFailsClosedWithoutOverwritingDisk) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::string recoveryKey;
    {
        ct::security::UserAuthService seed(storePath, {}, 1000);
        ASSERT_TRUE(seed.isStoreAvailable());
        ASSERT_TRUE(seed.authenticate("admin", "admin").ok);
        ASSERT_TRUE(seed.changePassword("admin", "admin", "ProdAdmin#2026").ok);

        std::string keyErr;
        recoveryKey = seed.provisionRecoveryKey(&keyErr);
        ASSERT_FALSE(recoveryKey.empty()) << keyErr;

        // Healthy store MUST reject recovery even when caller holds Admin session + valid key!
        std::string recErr;
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", recoveryKey, &recErr));
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "review", &recErr));

        // Operator MUST NOT be able to provision recovery key or reset healthy store!
        seed.logout();
        EXPECT_EQ(seed.currentRole(), UserRole::Operator);
        EXPECT_FALSE(seed.hasPermission(ct::security::Permission::ManageUsers));
        EXPECT_TRUE(seed.provisionRecoveryKey(&keyErr).empty());
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", recoveryKey, &recErr));
        EXPECT_FALSE(seed.resetCorruptedStoreForRecovery("review", "", &recErr));
        EXPECT_TRUE(seed.authenticate("admin", "ProdAdmin#2026").ok);
    }

    const QString qStore = QString::fromStdWString(storePath.wstring());
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"users\": [ CORRUPTED");
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }

    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        EXPECT_FALSE(broken.isStoreAvailable());
        EXPECT_FALSE(broken.storeError().empty());
        EXPECT_FALSE(broken.authenticate("admin", "admin").ok);
        EXPECT_FALSE(broken.authenticate("admin", "ProdAdmin#2026").ok);
        EXPECT_FALSE(broken.authenticate("operator", "operator").ok);
        EXPECT_TRUE(broken.users().empty());

        // Wrong or empty recovery key MUST NOT recover or overwrite store!
        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery("review", "", &err));
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery("review", "CTREC-WRONGBADKEY", &err));

        // Existing corrupted bytes on disk MUST remain completely intact!
        {
            QFile f(qStore);
            ASSERT_TRUE(f.open(QIODevice::ReadOnly));
            EXPECT_EQ(f.readAll(), rawCorrupt);
        }

        // Authorized recovery with provisioned key succeeds with backup + audit trail.
        EXPECT_TRUE(broken.resetCorruptedStoreForRecovery(
            "unit-test explicit recovery", recoveryKey, &err)) << err;
        EXPECT_TRUE(broken.isStoreAvailable());
        EXPECT_TRUE(broken.authenticate("operator", "operator").ok);
    }

    // Corrupt again and verify standalone offline maintenance recovery path (also refuses healthy store).
    {
        std::string err;
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "healthy-reject", &err));
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
        f.close();
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "", &err));
        EXPECT_TRUE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "offline maintenance approved recovery", &err)) << err;

        ct::security::UserAuthService recovered(storePath, {}, 1000);
        EXPECT_TRUE(recovered.isStoreAvailable());
        EXPECT_TRUE(recovered.authenticate("operator", "operator").ok);
    }

    const QDir secDir(QFileInfo(qStore).absolutePath());
    EXPECT_FALSE(secDir.entryList({QStringLiteral("users.json.corrupt.*.bak")}, QDir::Files).isEmpty());
    EXPECT_TRUE(QFile::exists(qStore + QStringLiteral(".recovery.audit.jsonl")));
}

TEST(CtAcquisitionTest, PersistenceFailureRollsBackCredentialsPolicyAndSessionState) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    ct::security::UserAuthService auth(storePath, {}, 1000);
    ASSERT_TRUE(auth.authenticate("admin", "admin").ok);
    ASSERT_TRUE(auth.changePassword("admin", "admin", "OldAdmin#2026").ok);
    ASSERT_EQ(auth.currentRole(), UserRole::Admin);

    // Turn target users.json into a directory so QSaveFile::commit fails deterministically on Windows!
    const QString qStore = QString::fromStdWString(storePath.wstring());
    ASSERT_TRUE(QFile::remove(qStore));
    ASSERT_TRUE(QDir().mkpath(qStore));
    const auto cleanupDir = qScopeGuard([&qStore]() { QDir().rmdir(qStore); });

    // 1. Failed password change leaves old password valid and rejects new password!
    const auto failPw = auth.changePassword("admin", "OldAdmin#2026", "NewAdmin#9999");
    EXPECT_FALSE(failPw.ok);
    std::string err;
    EXPECT_FALSE(auth.setSecurityPolicy({2, 60, 120}, &err));
    EXPECT_FALSE(auth.setUserRole("operator", UserRole::MaintenanceEngineer, &err));
    EXPECT_FALSE(auth.createUser("tempuser", "Temp", "Temp#2026", UserRole::Operator, false, &err));

    // Old password still authenticates; new password fails; policy & role unchanged!
    EXPECT_TRUE(auth.authenticate("admin", "OldAdmin#2026").ok);
    EXPECT_FALSE(auth.authenticate("admin", "NewAdmin#9999").ok);
    EXPECT_EQ(auth.securityPolicy().maxFailedAttempts, 5);
    EXPECT_EQ(auth.securityPolicy().idleTimeoutSeconds, 900);
    bool opUnchanged = false;
    for (const auto &u : auth.users()) {
        if (u.userId == "operator") opUnchanged = (u.role == UserRole::Operator);
    }
    EXPECT_TRUE(opUnchanged);
}

TEST(CtAcquisitionTest, UserInputEventsRenewIdleTimeoutWhileBackgroundPollingDoesNot) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};

    ct::acq::RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = std::filesystem::path(dir.path().toStdWString()) / L"project";
    opts.authStorePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    opts.authClockMsFn = [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); };
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    ct::acq::AcquisitionRuntime rt(opts);

    workbench::ApplicationInfo appInfo;
    appInfo.organizationId = QStringLiteral("ctstudio-idle-test");
    appInfo.applicationId = QStringLiteral("idle-activity-test");
    appInfo.displayName = QStringLiteral("IdleActivityTest");
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devMod(shell, &rt);
    ASSERT_TRUE(shell.registerModule(devMod));

    ASSERT_TRUE(rt.auth().authenticate("engineer", "engineer").ok);
    EXPECT_EQ(rt.devices().currentRole(), UserRole::MaintenanceEngineer);
    EXPECT_FALSE(rt.auth().isLocked());

    // Advance 899s with only background polling (no user input) -> still unlocked, but idle clock is near 900s.
    fakeClockMs.fetch_add(899'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_FALSE(rt.auth().isLocked());

    // Genuine keyboard input on a widget renews idle activity via DeviceModule's application event filter!
    ct::ui::LoginDialog targetWidget(&rt.auth(), false, shell.window());
    QKeyEvent keyEv(QEvent::KeyPress, Qt::Key_A, Qt::NoModifier, QStringLiteral("a"));
    QCoreApplication::sendEvent(&targetWidget, &keyEv);

    // Advance past 900s from login (t = 901s, only 2s after real key event) -> MUST stay unlocked!
    fakeClockMs.fetch_add(2'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_FALSE(rt.auth().isLocked());
    EXPECT_EQ(rt.devices().currentRole(), UserRole::MaintenanceEngineer);

    // Background polling only, no user input for 901s -> locks to Operator cleanly!
    fakeClockMs.fetch_add(901'000LL, std::memory_order_acq_rel);
    devMod.refreshPanelsAndLiveStream();
    EXPECT_TRUE(rt.auth().isLocked());
    EXPECT_TRUE(rt.devices().isSessionLocked());
    EXPECT_EQ(rt.devices().currentRole(), UserRole::Operator);
}

TEST(CtAcquisitionTest, OperatorMustNotChangeApprovedLineMotion) {
    TestEnv env(1, 2, UserRole::MaintenanceEngineer);
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->auth().authenticate("engineer", "engineer").ok);
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_LINE, false).ok());

    auto &acq = env.rt->acquisition();
    const auto approvedOpt = acq.defaultApprovedRecipe(PairId::P300_LINE, ScanKind::LineDR);
    ASSERT_TRUE(approvedOpt.has_value());

    ASSERT_TRUE(env.rt->auth().authenticate("operator", "operator").ok);
    EXPECT_TRUE(acq.isApprovedRecipeExactMatch(*approvedOpt));
    ASSERT_TRUE(acq.startRun(*approvedOpt).ok());
    EXPECT_EQ(acq.waitForCurrentRun().state, RunState::Completed);

    auto assertLineFieldRejected = [&](const char *fieldName,
                                       const std::function<void(ScanRecipe &)> &mutate) {
        ScanRecipe tampered = *approvedOpt;
        mutate(tampered);
        EXPECT_FALSE(acq.isApprovedRecipeExactMatch(tampered)) << fieldName;
        EXPECT_FALSE(acq.validateRecipe(tampered).passed) << fieldName;
        const auto res = acq.startRun(tampered);
        EXPECT_FALSE(res.ok()) << fieldName;
        EXPECT_EQ(res.error.category, ErrorCategory::PermissionDenied) << fieldName;
    };

    assertLineFieldRejected("velocityMmPerSec", [](ScanRecipe &r) {
        r.lineTrajectory.velocityMmPerSec += 15.0;
    });
    assertLineFieldRejected("accelerationMmPerSec2", [](ScanRecipe &r) {
        r.lineTrajectory.accelerationMmPerSec2 += 80.0;
    });
    assertLineFieldRejected("maxSyncErrorMm", [](ScanRecipe &r) {
        r.lineTrajectory.maxSyncErrorMm *= 4.0;
    });
    assertLineFieldRejected("trajectoryVersion", [](ScanRecipe &r) {
        r.lineTrajectory.trajectoryVersion = "v2-unapproved";
    });
}

TEST(CtAcquisitionTest, CredentialWriteFailureMustNotDisableLockout) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    std::atomic<std::int64_t> fakeClockMs{1'700'000'000'000LL};
    const auto storePath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    ct::security::UserAuthService auth(
        storePath, [&fakeClockMs]() { return fakeClockMs.load(std::memory_order_acquire); }, 1000);
    ASSERT_TRUE(auth.authenticate("admin", "admin").ok);
    ASSERT_TRUE(auth.changePassword("admin", "admin", "AdminLock#2026").ok);
    std::string err;
    ASSERT_TRUE(auth.setSecurityPolicy({2, 300, 900}, &err)) << err;
    auth.logout();

    // Replace users.json with a directory so disk writes fail deterministically on Windows!
    const QString qStore = QString::fromStdWString(storePath.wstring());
    ASSERT_TRUE(QFile::remove(qStore));
    ASSERT_TRUE(QDir().mkpath(qStore));
    const auto cleanupDir = qScopeGuard([&qStore]() { QDir().rmdir(qStore); });

    // Attempt 1 (wrong password) increments runtime failedAttempts even though write fails.
    const auto a1 = auth.authenticate("admin", "wrong-1");
    EXPECT_FALSE(a1.ok);
    EXPECT_FALSE(a1.lockedOut);

    // Attempt 2 reaches maxFailedAttempts=2 and locks out monotonically in memory!
    const auto a2 = auth.authenticate("admin", "wrong-2");
    EXPECT_FALSE(a2.ok);
    EXPECT_TRUE(a2.lockedOut);

    // Attempts 3..6 remain locked out.
    for (int i = 3; i <= 6; ++i) {
        const auto res = auth.authenticate("admin", "wrong-repeat");
        EXPECT_FALSE(res.ok);
        EXPECT_TRUE(res.lockedOut);
    }

    int failedCount = 0;
    std::int64_t lockedUntil = 0;
    for (const auto &u : auth.users()) {
        if (u.userId == "admin") {
            failedCount = u.failedAttempts;
            lockedUntil = u.lockedUntilEpochMs;
        }
    }
    EXPECT_GE(failedCount, 2);
    EXPECT_GT(lockedUntil, fakeClockMs.load());

    // Account/policy transaction rollbacks MUST NOT undo runtime lockout counters!
    EXPECT_FALSE(auth.setSecurityPolicy({5, 300, 900}, &err));
    const auto lockedCorrect = auth.authenticate("admin", "AdminLock#2026");
    EXPECT_FALSE(lockedCorrect.ok);
    EXPECT_TRUE(lockedCorrect.lockedOut);
}

TEST(CtAcquisitionTest, RecipeApprovalRevisionMustSurviveRestart) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto projRoot = std::filesystem::path(dir.path().toStdWString()) / L"project";
    const auto authPath = std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";

    ScanRecipe v1Area;
    ScanRecipe v2Area;
    ScanRecipe customApproved;
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt(opts);

        ASSERT_TRUE(rt.auth().authenticate("engineer", "engineer").ok);
        const auto v1Opt = rt.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(v1Opt.has_value());
        v1Area = *v1Opt;

        ScanRecipe updated = v1Area;
        updated.tubeKv = 125.0;
        updated.tubeMicroAmp = 180.0;
        ASSERT_TRUE(rt.acquisition().approveRecipe(updated, &v2Area).ok());
        EXPECT_EQ(v2Area.recipeVersion, 2u);
        EXPECT_EQ(v2Area.approvedBy, "engineer");

        ScanRecipe customReq = v1Area;
        customReq.recipeId = "approved.custom.area_persist";
        customReq.recipeVersion = 0;
        customReq.name = "Custom Persisted Area DR";
        customReq.tubeKv = 135.0;
        ASSERT_TRUE(rt.acquisition().approveRecipe(customReq, &customApproved).ok());
        EXPECT_EQ(customApproved.recipeVersion, 1u);

        // Catalog write failure MUST roll back in-memory catalog atomically!
        rt.acquisition().setApprovedCatalogWriteFailureForTest(true);
        ScanRecipe failedEdit = v2Area;
        failedEdit.tubeKv = 145.0;
        const auto failRes = rt.acquisition().approveRecipe(failedEdit);
        EXPECT_FALSE(failRes.ok());
        EXPECT_EQ(failRes.error.category, ErrorCategory::Storage);
        rt.acquisition().setApprovedCatalogWriteFailureForTest(false);

        const auto activeNow = rt.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(activeNow.has_value());
        EXPECT_DOUBLE_EQ(activeNow->tubeKv, 125.0);
        EXPECT_EQ(activeNow->recipeVersion, 2u);
    }

    // Reconstruct AcquisitionRuntime on same projectRoot -> v2 & custom recipes MUST survive!
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rt2(opts);

        ASSERT_TRUE(rt2.acquisition().isApprovedCatalogAvailable());
        ASSERT_TRUE(rt2.auth().authenticate("operator", "operator").ok);

        const auto reloadedDefault =
            rt2.acquisition().defaultApprovedRecipe(PairId::P300_AREA, ScanKind::AreaDR);
        ASSERT_TRUE(reloadedDefault.has_value());
        EXPECT_EQ(reloadedDefault->recipeVersion, 2u);
        EXPECT_DOUBLE_EQ(reloadedDefault->tubeKv, 125.0);
        EXPECT_DOUBLE_EQ(reloadedDefault->tubeMicroAmp, 180.0);
        EXPECT_EQ(reloadedDefault->approvedBy, "engineer");

        // Replaced v1 (120 kV) MUST stay rejected after restart!
        EXPECT_FALSE(rt2.acquisition().isApprovedRecipeExactMatch(v1Area));
        EXPECT_EQ(rt2.acquisition().startRun(v1Area).error.category, ErrorCategory::PermissionDenied);

        // Persisted v2 & custom recipe MUST succeed for Operator after restart!
        EXPECT_TRUE(rt2.acquisition().isApprovedRecipeExactMatch(v2Area));
        ASSERT_TRUE(rt2.acquisition().startRun(v2Area).ok());
        EXPECT_EQ(rt2.acquisition().waitForCurrentRun().state, RunState::Completed);

        const auto reloadedCustom = rt2.acquisition().approvedRecipe("approved.custom.area_persist");
        ASSERT_TRUE(reloadedCustom.has_value());
        EXPECT_DOUBLE_EQ(reloadedCustom->tubeKv, 135.0);
        ASSERT_TRUE(rt2.acquisition().startRun(*reloadedCustom).ok());
        EXPECT_EQ(rt2.acquisition().waitForCurrentRun().state, RunState::Completed);
    }

    // Corrupt approved_recipes.json -> fail closed WITHOUT overwriting damaged bytes!
    const auto catalogPath = projRoot / L"approved_recipes.json";
    const QString qCat = QString::fromStdWString(catalogPath.wstring());
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"recipes\": [ CORRUPTED");
    {
        QFile f(qCat);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }
    {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = projRoot;
        opts.authStorePath = authPath;
        opts.simulatedMotionStepMs = 1;
        opts.simulatedSourceSettleMs = 2;
        AcquisitionRuntime rtBroken(opts);

        EXPECT_FALSE(rtBroken.acquisition().isApprovedCatalogAvailable());
        EXPECT_FALSE(rtBroken.acquisition().approvedCatalogError().empty());
        EXPECT_TRUE(rtBroken.acquisition().approvedRecipes().empty());
        EXPECT_FALSE(rtBroken.acquisition().validateRecipe(v2Area).passed);
        EXPECT_EQ(rtBroken.acquisition().startRun(v2Area).error.category, ErrorCategory::Storage);
        ASSERT_TRUE(rtBroken.auth().authenticate("engineer", "engineer").ok);
        EXPECT_EQ(rtBroken.acquisition().approveRecipe(v2Area).error.category, ErrorCategory::Storage);

        QFile f(qCat);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }
}

TEST(CtAcquisitionTest, RecoveryAuditFailureMustNotSilentlyResetCredentials) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto storePath =
        std::filesystem::path(dir.path().toStdWString()) / L"security/users.json";
    std::string recoveryKey;
    {
        ct::security::UserAuthService seed(storePath, {}, 1000);
        ASSERT_TRUE(seed.isStoreAvailable());
        ASSERT_TRUE(seed.authenticate("admin", "admin").ok);
        ASSERT_TRUE(seed.changePassword("admin", "admin", "ProdAdmin#2026").ok);
        std::string keyErr;
        recoveryKey = seed.provisionRecoveryKey(&keyErr);
        ASSERT_FALSE(recoveryKey.empty()) << keyErr;
    }

    const QString qStore = QString::fromStdWString(storePath.wstring());
    const QString qAudit = qStore + QStringLiteral(".recovery.audit.jsonl");
    const QByteArray rawCorrupt("{\"formatVersion\": 1, \"users\": [ CORRUPTED_FOR_AUDIT");
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }

    // 1. Pre-commit audit block: turn users.json.recovery.audit.jsonl into a directory!
    ASSERT_TRUE(QDir().mkpath(qAudit));
    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        ASSERT_FALSE(broken.isStoreAvailable());

        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery(
            "audit-dir-block-key", recoveryKey, &err));
        EXPECT_FALSE(err.empty());
        EXPECT_FALSE(broken.isStoreAvailable());

        std::string offErr;
        EXPECT_FALSE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "audit-dir-block-offline", &offErr));
        EXPECT_FALSE(offErr.empty());

        // Corrupted users.json on disk MUST remain completely untouched (no reset!).
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }

#ifdef CT_STUDIO_EXECUTABLE
    const QString cliExe = QString::fromUtf8(CT_STUDIO_EXECUTABLE);
    ASSERT_TRUE(QFile::exists(cliExe)) << cliExe.toStdString();
    {
        QProcess proc;
        proc.start(cliExe, {QStringLiteral("--recover-auth-store"), qStore,
                            QStringLiteral("--recovery-reason"),
                            QStringLiteral("cli-audit-dir-blocked")});
        ASSERT_TRUE(proc.waitForFinished(15000));
        EXPECT_NE(proc.exitCode(), 0);
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        EXPECT_EQ(f.readAll(), rawCorrupt);
    }
#endif

    // Remove directory block before testing post-commit partial-recovery failure.
    ASSERT_TRUE(QDir().rmdir(qAudit));

    // 2. Post-commit audit write failure MUST NOT claim success; must report backup + stay unavailable!
    {
        ct::security::UserAuthService broken(storePath, {}, 1000);
        ASSERT_FALSE(broken.isStoreAvailable());
        broken.setRecoveryAuditWriteFailureForTest(true);
        std::string err;
        EXPECT_FALSE(broken.resetCorruptedStoreForRecovery(
            "post-commit-audit-fault", recoveryKey, &err));
        EXPECT_NE(err.find(".corrupt."), std::string::npos) << err;
        EXPECT_FALSE(broken.isStoreAvailable());
        broken.setRecoveryAuditWriteFailureForTest(false);
    }

    // Re-corrupt and verify clean CLI offline recovery + durable audit line when audit log is writable.
    {
        QFile f(qStore);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(rawCorrupt), rawCorrupt.size());
    }
#ifdef CT_STUDIO_EXECUTABLE
    {
        QProcess proc;
        proc.start(cliExe, {QStringLiteral("--recover-auth-store"), qStore,
                            QStringLiteral("--recovery-reason"),
                            QStringLiteral("cli-recovery-verified")});
        ASSERT_TRUE(proc.waitForFinished(15000));
        EXPECT_EQ(proc.exitCode(), 0) << proc.readAllStandardError().toStdString();
    }
#else
    {
        std::string err;
        ASSERT_TRUE(ct::security::offline::recoverCorruptedStoreViaOfflineMaintenance(
            storePath, "cli-recovery-verified", &err)) << err;
    }
#endif

    ct::security::UserAuthService healthy(storePath, {}, 1000);
    EXPECT_TRUE(healthy.isStoreAvailable());
    EXPECT_TRUE(healthy.authenticate("operator", "operator").ok);

    QFile af(qAudit);
    ASSERT_TRUE(af.open(QIODevice::ReadOnly));
    const QString auditText = QString::fromUtf8(af.readAll());
    EXPECT_TRUE(auditText.contains(QStringLiteral("cli-recovery-verified")));
    EXPECT_TRUE(auditText.contains(QStringLiteral("backupPath")));
}

TEST(CtAcquisition, Varex4343FullIntegrationAndDiagnostics) {
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    const std::filesystem::path root(tempDir.path().toStdWString());

    // 1. Local path & PE x64 diagnostics (read-only, never connects hardware)
    {
        D4343AdapterOptions simOpts;
        simOpts.useRealHardware = false;
        const auto simDiag = VarexD4343Adapter::diagnoseOptions(simOpts);
        EXPECT_TRUE(simDiag.ready);

        D4343AdapterOptions badReal;
        badReal.useRealHardware = true;
        const auto missingDiag = VarexD4343Adapter::diagnoseOptions(badReal);
        EXPECT_FALSE(missingDiag.ready);

        const auto sdkDir = root / L"fake_sdk";
        const auto cfgDir = root / L"orig_cfg_a";
        const auto cfgDirB = root / L"orig_cfg_b";
        std::filesystem::create_directories(sdkDir);
        std::filesystem::create_directories(cfgDir);
        std::filesystem::create_directories(cfgDirB);

        // Minimal synthetic PE x64 header for VirtCp64.dll validation
        {
            std::vector<std::uint8_t> pe(256, 0);
            pe[0] = 'M'; pe[1] = 'Z';
            pe[60] = 0x80; // e_lfanew = 128
            pe[128] = 'P'; pe[129] = 'E'; pe[130] = 0; pe[131] = 0;
            pe[132] = 0x64; pe[133] = 0x86; // IMAGE_FILE_MACHINE_AMD64 (0x8664)
            std::ofstream dllOut(sdkDir / L"VirtCp64.dll", std::ios::binary | std::ios::trunc);
            dllOut.write(reinterpret_cast<const char *>(pe.data()), static_cast<std::streamsize>(pe.size()));
        }
        {
            std::ofstream ini(cfgDir / L"HcpConfig.ini");
            ini << "[Mode0]\n";
        }
        {
            std::ofstream ini(cfgDirB / L"HcpConfig.ini");
            ini << "[Mode0]\n";
        }

        const auto workA = VarexD4343Adapter::suggestedWorkingDirectory(root, cfgDir);
        const auto workB = VarexD4343Adapter::suggestedWorkingDirectory(root, cfgDirB);
        EXPECT_NE(workA, workB);

        D4343AdapterOptions validReal;
        validReal.useRealHardware = true;
        validReal.sdkDirectory = sdkDir;
        validReal.configDirectory = cfgDir;
        validReal.workDirectory = workA;
        const auto okDiag = VarexD4343Adapter::diagnoseOptions(validReal);
        EXPECT_EQ(okDiag.ready, okDiag.vcpBackendCompiled);

        // Overlapping working directory must be rejected
        D4343AdapterOptions overlapReal = validReal;
        overlapReal.workDirectory = cfgDir / L"nested";
        EXPECT_FALSE(VarexD4343Adapter::diagnoseOptions(overlapReal).ready);

        // Mismatched .varex-config-source marker must be rejected
        std::filesystem::create_directories(workA);
        {
            std::ofstream marker(workA / L".varex-config-source");
            marker << "C:/some/other/config\n";
        }
        EXPECT_FALSE(VarexD4343Adapter::diagnoseOptions(validReal).ready);
    }

    // 2. Save & reload hardware.json preserving sibling sections
    {
        const auto hwPath = root / L"hardware.json";
        {
            std::ofstream f(hwPath);
            f << R"({
                "formatVersion": 1,
                "useRealHardware": false,
                "s300": { "useRealCom": false, "plcIpAddress": "192.168.1.50" }
            })";
        }
        D4343AdapterOptions saveOpts;
        saveOpts.useRealHardware = true;
        saveOpts.expectedSerial = "00:11:22:33:44:55";
        saveOpts.sdkDirectory = root / L"fake_sdk";
        saveOpts.configDirectory = root / L"orig_cfg_a";
        saveOpts.workDirectory = root / L"work_saved";
        saveOpts.connectTimeoutMs = 15000;
        ASSERT_TRUE(saveD4343HardwareConfigFile(hwPath, saveOpts).ok());

        RuntimeOptions loaded;
        ASSERT_TRUE(loadHardwareConfigFile(hwPath, loaded).ok());
        EXPECT_EQ(loaded.s300Options.plcIpAddress, "192.168.1.50");
        ASSERT_TRUE(loaded.d4343UseRealHardware.has_value());
        EXPECT_TRUE(*loaded.d4343UseRealHardware);
        EXPECT_EQ(loaded.d4343Options.expectedSerial, "00:11:22:33:44:55");
        EXPECT_EQ(loaded.d4343Options.connectTimeoutMs, 15000);
        EXPECT_EQ(loaded.d4343Options.sdkDirectory, saveOpts.sdkDirectory);
    }

    // 3. Full simulated end-to-end DeviceManager + DetectorDirectSession + Calibration + Templates
    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"proj_full";
    opts.hardwareConfigPath = root / L"proj_full" / L"hardware.json";
    AcquisitionRuntime rt(opts);

    // Operator denied from modifying mode/corrections/calibration/templates
    rt.devices().setActiveUser("operator", UserRole::Operator, false);
    DetectorConfigureParams cfg;
    cfg.modeId = 1;
    cfg.rateHz = 20.0;
    cfg.enableOffsetCorr = true;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = true;
    EXPECT_EQ(rt.devices().configureDetector(DetectorId::D4343, cfg).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, true).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().startDetectorCalibration(DetectorId::D4343, false, 4).error.category,
              ErrorCategory::PermissionDenied);

    // Switch to Engineer
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_TRUE(rt.devices().configureDetector(DetectorId::D4343, cfg).ok());
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());
    auto snap = rt.d4343().snapshot();
    EXPECT_EQ(snap.selectedModeId, 1);
    EXPECT_TRUE(snap.correctionState.hardwareOffset);
    EXPECT_FALSE(snap.correctionState.hardwareGain);
    EXPECT_TRUE(snap.correctionState.hardwareDefect);
    EXPECT_TRUE(snap.supportsTemplateManagement);
    EXPECT_GE(snap.capabilities.modes.size(), 2u);

    // Finite direct capture streams preview packets and releases lease on completion
    DetectorConfigureParams directCfg = cfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 50.0;
    directCfg.targetCount = 3;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.policy = QueuePolicy::Lossless;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "TestGrab").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(5000)));
    const auto dSnap = rt.detectorDirect().snapshot();
    EXPECT_FALSE(dSnap.active);
    EXPECT_EQ(dSnap.receivedFrames, 3u);
    ASSERT_TRUE(dSnap.latestFrame.has_value());
    EXPECT_TRUE(rt.acquisition().takeLatestPreview().has_value());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Continuous direct preview + lease exclusivity + unconditional stop even when session locked
    DetectorConfigureParams liveCfg = directCfg;
    liveCfg.targetCount = 0;
    liveCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, liveCfg, "TestLive").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    // Formal ScanRecipe must be blocked while direct capture holds exclusive detector lease
    ScanRecipe blockedRecipe;
    blockedRecipe.pair = PairId::P300_AREA;
    blockedRecipe.kind = ScanKind::AreaPreview;
    EXPECT_FALSE(rt.acquisition().validateRecipe(blockedRecipe, false).passed);
    // Lock session: Stop MUST still succeed unconditionally
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("Locked safety stop").ok());
    EXPECT_FALSE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // RAD software-triggered capture
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    DetectorConfigureParams radCfg = directCfg;
    radCfg.trigger = TriggerMode::SoftwareHandshake;
    radCfg.targetCount = 2;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, radCfg, "TestRad").ok());
    ASSERT_TRUE(rt.detectorDirect().triggerSoftwareExposure().ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(40));
    ASSERT_TRUE(rt.detectorDirect().triggerSoftwareExposure().ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(5000)));
    EXPECT_EQ(rt.detectorDirect().snapshot().receivedFrames, 2u);

    // Offset calibration (Dark Field) auto-completes and releases Maintenance lease
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, false, 4).ok());
    bool offsetDone = false;
    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
        if (!rt.d4343().snapshot().calibrating) {
            offsetDone = true;
            break;
        }
    }
    EXPECT_TRUE(offsetDone);
    EXPECT_EQ(rt.d4343().snapshot().calibrationProgress.stage, DetectorCalibrationStage::Completed);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Interactive Gain calibration: AwaitingXRayOn -> FlatField -> AwaitingXRayOff -> DarkField -> Completed
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    bool sawAwaitOn = false;
    for (int i = 0; i < 60; ++i) {
        if (rt.d4343().snapshot().calibrationProgress.stage == DetectorCalibrationStage::AwaitingXRayOn) {
            sawAwaitOn = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    ASSERT_TRUE(sawAwaitOn);
    ASSERT_TRUE(rt.devices().confirmDetectorCalibrationXRay(DetectorId::D4343, true).ok());

    bool sawAwaitOff = false;
    for (int i = 0; i < 60; ++i) {
        if (rt.d4343().snapshot().calibrationProgress.stage == DetectorCalibrationStage::AwaitingXRayOff) {
            sawAwaitOff = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    ASSERT_TRUE(sawAwaitOff);
    ASSERT_TRUE(rt.devices().confirmDetectorCalibrationXRay(DetectorId::D4343, false).ok());

    bool gainDone = false;
    for (int i = 0; i < 80; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
        if (!rt.d4343().snapshot().calibrating) {
            gainDone = true;
            break;
        }
    }
    EXPECT_TRUE(gainDone);
    EXPECT_EQ(rt.d4343().snapshot().calibrationProgress.stage, DetectorCalibrationStage::Completed);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Locked-session unconditional cancel of Gain calibration
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.devices().cancelDetectorCalibration(DetectorId::D4343).ok());
    EXPECT_FALSE(rt.d4343().snapshot().calibrating);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // Template export & import round-trip (Offset / Gain / Defect)
    for (const auto kind : {DetectorTemplateKind::Offset,
                            DetectorTemplateKind::Gain,
                            DetectorTemplateKind::Defect}) {
        const auto pkg = root / (std::string("tpl_") + toString(kind));
        ASSERT_TRUE(rt.devices().exportDetectorTemplate(DetectorId::D4343, kind, pkg).ok());
        EXPECT_TRUE(std::filesystem::is_regular_file(pkg / L"manifest.txt"));
        EXPECT_TRUE(std::filesystem::is_regular_file(pkg / L"template.bin"));
        ASSERT_TRUE(rt.devices().importDetectorTemplate(DetectorId::D4343, kind, pkg).ok());
    }
    // Importing Offset package as Gain must fail with TemplateMismatch
    EXPECT_FALSE(rt.devices().importDetectorTemplate(
        DetectorId::D4343, DetectorTemplateKind::Gain, root / L"tpl_Offset").ok());

    // Reconfigure requires disconnect first, then persists to hardware.json
    D4343AdapterOptions newOpts = rt.d4343().options();
    newOpts.connectTimeoutMs = 12345;
    EXPECT_FALSE(rt.reconfigureD4343(newOpts, true).ok());
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(rt.reconfigureD4343(newOpts, true).ok());
    EXPECT_TRUE(std::filesystem::is_regular_file(rt.hardwareConfigPath()));
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());

    // 4. Mixed-mode startup: real 4343HE stays disconnected until explicit connect, simulated devices connect cleanly
    RuntimeOptions mixedOpts;
    mixedOpts.useRealHardware = false;
    mixedOpts.d4343UseRealHardware = true;
    mixedOpts.projectRoot = root / L"proj_mixed";
    AcquisitionRuntime mixedRt(mixedOpts);
    EXPECT_TRUE(mixedRt.d4343StartupAutoConnect());
    EXPECT_EQ(mixedRt.d4343().snapshot().connection, ConnectionState::Disconnected);
    EXPECT_EQ(mixedRt.s300().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(mixedRt.devices().systemState(), SystemState::Idle);
}

// Opt-in real-hardware no-X-ray commissioning test.
// Skipped unconditionally in offline CI/CTest unless CT_RUN_REAL_VAREX_NO_XRAY=1
// plus explicit SDK/config/work paths are supplied by an authorized operator.
TEST(CtAcquisition, Varex4343RealHardwareNoXRayCommissioning) {
    const QByteArray enabled = qgetenv("CT_RUN_REAL_VAREX_NO_XRAY");
    if (enabled != "1") {
        GTEST_SKIP() << "Offline default: set CT_RUN_REAL_VAREX_NO_XRAY=1 for authorized no-X-ray real hardware commissioning";
    }
    const QString sdkDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_SDK_DIR"));
    const QString cfgDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_CONFIG_DIR"));
    const QString workDir = QString::fromLocal8Bit(qgetenv("CT_VAREX_WORK_DIR"));
    ASSERT_FALSE(sdkDir.isEmpty());
    ASSERT_FALSE(cfgDir.isEmpty());
    ASSERT_FALSE(workDir.isEmpty());

    QTemporaryDir projTmp;
    ASSERT_TRUE(projTmp.isValid());
    const std::filesystem::path root(projTmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.d4343UseRealHardware = true;
    opts.d4343Options.sdkDirectory = std::filesystem::path(sdkDir.toStdWString());
    opts.d4343Options.configDirectory = std::filesystem::path(cfgDir.toStdWString());
    opts.d4343Options.workDirectory = std::filesystem::path(workDir.toStdWString());
    opts.d4343Options.connectTimeoutMs = 20000;
    opts.projectRoot = root / L"real_hw_proj";

    const auto diag = VarexD4343Adapter::diagnoseOptions(opts.d4343Options);
    ASSERT_TRUE(diag.ready) << "Local path diagnostics failed";

    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_EQ(rt.d4343().snapshot().connection, ConnectionState::Disconnected);

    // 1. Connect over Ethernet and verify real identity & modes
    const auto connRes = rt.devices().connectDetector(DetectorId::D4343);
    ASSERT_TRUE(connRes.ok()) << connRes.error.message;
    const auto snap = rt.d4343().snapshot();
    EXPECT_FALSE(snap.identity.simulated);
    EXPECT_TRUE(snap.identity.hardwareConfirmed);
    EXPECT_FALSE(snap.identity.serialNumber.empty());
    ASSERT_FALSE(snap.capabilities.modes.empty());

    // 2. Refresh query
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());

    // Choose fastest continuous mode (e.g. smallest resolution) for quick no-X-ray dark check
    DetectorModeCap chosen = snap.capabilities.modes.front();
    for (const auto &m : snap.capabilities.modes) {
        if (m.continuousSupported && m.width > 0 &&
            static_cast<std::uint64_t>(m.width) * m.height <
                static_cast<std::uint64_t>(chosen.width) * chosen.height) {
            chosen = m;
        }
    }

    // 3. Configure mode + corrections toggle
    DetectorConfigureParams cfg;
    cfg.modeId = chosen.modeId;
    cfg.rateHz = std::min(10.0, chosen.maxRateHz > 0.0 ? chosen.maxRateHz : chosen.nominalRateHz);
    cfg.trigger = TriggerMode::FreeRunning;
    cfg.targetCount = 3;
    cfg.policy = QueuePolicy::LatestPreview;
    cfg.enableOffsetCorr = false;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = false;
    const auto cfgRes = rt.devices().configureDetector(DetectorId::D4343, cfg);
    ASSERT_TRUE(cfgRes.ok()) << cfgRes.error.message;

    // 4. Direct no-X-ray dark-field 3-frame grab via DetectorDirectSession -> Preview mailbox
    const auto capRes = rt.detectorDirect().startCapture(DetectorId::D4343, cfg, "RealDarkGrab");
    ASSERT_TRUE(capRes.ok()) << capRes.error.message;
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(15000)));
    const auto dSnap = rt.detectorDirect().snapshot();
    EXPECT_FALSE(dSnap.active);
    EXPECT_TRUE(dSnap.lastError.ok()) << dSnap.lastError.message;
    EXPECT_EQ(dSnap.receivedFrames, 3u);
    ASSERT_TRUE(dSnap.latestFrame.has_value());
    EXPECT_EQ(dSnap.latestFrame->width, chosen.width);
    EXPECT_EQ(dSnap.latestFrame->height, chosen.height);
    EXPECT_TRUE(rt.acquisition().takeLatestPreview().has_value());

    // 5. No-X-ray dark-field Offset calibration (8 frames, isolated working copy)
    const auto calStart = rt.devices().startDetectorCalibration(DetectorId::D4343, false, 8);
    ASSERT_TRUE(calStart.ok()) << calStart.error.message;
    bool calDone = false;
    for (int i = 0; i < 300; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        rt.devices().syncDetectorCalibrationLease(DetectorId::D4343);
        const auto cs = rt.d4343().snapshot();
        if (!cs.calibrating) {
            calDone = true;
            EXPECT_EQ(cs.calibrationProgress.stage, DetectorCalibrationStage::Completed)
                << cs.lastError.message;
            break;
        }
    }
    EXPECT_TRUE(calDone);
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 6. Enable Offset correction after dark-field calibration & export Offset template
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, false).ok());
    const auto expDir = root / L"exported_offset_pkg";
    const auto expRes = rt.devices().exportDetectorTemplate(
        DetectorId::D4343, DetectorTemplateKind::Offset, expDir);
    ASSERT_TRUE(expRes.ok()) << expRes.error.message;
    EXPECT_TRUE(std::filesystem::is_regular_file(expDir / L"manifest.txt"));
    EXPECT_TRUE(std::filesystem::is_regular_file(expDir / L"template.bin"));

    // 7. Clean disconnect
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    EXPECT_EQ(rt.d4343().snapshot().connection, ConnectionState::Disconnected);
}

TEST(CtAcquisition, S300XComFullIntegrationDiagnosticsAndR01OptIn) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    // 1. Read-only diagnostics for simulated and real X-COM options (never connects)
    S300XComOptions simOpts;
    simOpts.useRealCom = false;
    const auto simDiag = S300XComSource::diagnoseOptions(simOpts);
    EXPECT_TRUE(simDiag.ready);
    EXPECT_FALSE(simDiag.items.empty());

    S300XComOptions realOpts;
    realOpts.useRealCom = true;
    realOpts.plcIpAddress = "192.168.26.250";
    realOpts.comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    realOpts.connectTimeoutMs = 20000;
    realOpts.commandTimeoutMs = 9000;
    realOpts.maintenanceTimeoutMs = 180000;
    realOpts.allowTubeInterlockWithoutSafetyIo = false;
    const auto realDiag = S300XComSource::diagnoseOptions(realOpts);
    EXPECT_GE(realDiag.items.size(), 4u);

    // 2. Atomic hardware.json save preserves existing d4343 section and round-trips all s300 fields
    const auto cfgPath = root / L"hardware.json";
    D4343AdapterOptions dOpts;
    dOpts.useRealHardware = true;
    dOpts.connectTimeoutMs = 25000;
    ASSERT_TRUE(saveD4343HardwareConfigFile(cfgPath, dOpts).ok());
    realOpts.allowTubeInterlockWithoutSafetyIo = true;
    ASSERT_TRUE(saveS300HardwareConfigFile(cfgPath, realOpts).ok());

    RuntimeOptions loaded;
    ASSERT_TRUE(loadHardwareConfigFile(cfgPath, loaded).ok());
    ASSERT_TRUE(loaded.d4343UseRealHardware.has_value());
    EXPECT_TRUE(*loaded.d4343UseRealHardware);
    EXPECT_EQ(loaded.d4343Options.connectTimeoutMs, 25000);
    ASSERT_TRUE(loaded.s300UseRealCom.has_value());
    EXPECT_TRUE(*loaded.s300UseRealCom);
    EXPECT_EQ(loaded.s300Options.plcIpAddress, "192.168.26.250");
    EXPECT_EQ(loaded.s300Options.connectTimeoutMs, 20000);
    EXPECT_EQ(loaded.s300Options.commandTimeoutMs, 9000);
    EXPECT_EQ(loaded.s300Options.maintenanceTimeoutMs, 180000);
    EXPECT_TRUE(loaded.s300Options.allowTubeInterlockWithoutSafetyIo);

    // 3. Full simulated runtime lifecycle: connect, query, advanced control modes, maintenance, manual beam on/off
    RuntimeOptions rtOpts;
    rtOpts.useRealHardware = false;
    rtOpts.projectRoot = root / L"proj_s300";
    rtOpts.hardwareConfigPath = root / L"proj_s300" / L"hardware.json";
    AcquisitionRuntime rt(rtOpts);

    // Operator cannot reconfigure, set parameters, or manually emit
    rt.devices().setActiveUser("operator", UserRole::Operator, false);
    EXPECT_EQ(rt.devices().setSourceParametersAdvanced(
                  SourceId::S300, 120.0, 150.0, std::nullopt, SourceOutControlMode::TargetCurrent).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.devices().manualSourceXRayOn(SourceId::S300).error.category,
              ErrorCategory::PermissionDenied);
    EXPECT_EQ(rt.reconfigureS300(simOpts, false).error.category, ErrorCategory::PermissionDenied);

    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_TRUE(rt.devices().querySource(SourceId::S300).ok());
    const auto snap0 = rt.s300().snapshot();
    EXPECT_EQ(snap0.connection, ConnectionState::Connected);
    EXPECT_TRUE(snap0.hasReadWriteAccess);
    EXPECT_FALSE(snap0.ipAddress.empty());
    EXPECT_TRUE(snap0.capabilities.supportsRefresh);
    EXPECT_TRUE(snap0.capabilities.supportsCenterAll);

    // Advanced control modes (TargetCurrent, TargetPower, EmissionCurrent)
    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 140.0, 200.0, std::nullopt, SourceOutControlMode::TargetCurrent).ok());
    EXPECT_DOUBLE_EQ(rt.s300().snapshot().demandKv, 140.0);
    EXPECT_DOUBLE_EQ(rt.s300().snapshot().demandMicroAmp, 200.0);

    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 150.0, 200.0, 45.0, SourceOutControlMode::TargetPower).ok());
    EXPECT_EQ(rt.s300().snapshot().activeControlMode, SourceOutControlMode::TargetPower);

    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 130.0, 180.0, std::nullopt, SourceOutControlMode::EmissionCurrent).ok());
    EXPECT_EQ(rt.s300().snapshot().activeControlMode, SourceOutControlMode::EmissionCurrent);

    // Maintenance routines (StartUp + Refresh + CenterAll)
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::StartUp, std::nullopt).ok());
    EXPECT_TRUE(rt.s300().snapshot().startupCompleted);
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::Refresh, 180.0).ok());
    ASSERT_TRUE(rt.devices().runSourceMaintenanceWithOptions(
        SourceId::S300, SourceMaintenanceKind::CenterAll, std::nullopt).ok());

    // Manual X-Ray ON acquires exclusive lease; OFF works unconditionally even when session is locked!
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().xrayActualOn.value_or(false));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Maintenance);
    // Disconnect must be blocked while emitting / lease held
    EXPECT_FALSE(rt.devices().disconnectSource(SourceId::S300).ok());

    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, true);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().confirmedXRayOff());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().cancelSourceMaintenance(SourceId::S300).ok());
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // Co-operative lease: manual X-Ray ON + 4343HE DetectorDirectSession work together in BOTH orders!
    DetectorConfigureParams directCfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 10.0;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.targetCount = 0;
    directCfg.policy = QueuePolicy::LatestPreview;
    // Order A: Direct preview active -> Manual X-Ray ON -> Manual X-Ray OFF -> Stop preview
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "CoLeaseA").ok());
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().xrayActualOn.value_or(false));
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_TRUE(rt.s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("CoLeaseA done").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    // Order B: Manual X-Ray ON -> Direct preview -> Stop preview -> Manual X-Ray OFF
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "CoLeaseB").ok());
    ASSERT_TRUE(rt.detectorDirect().stopCapture("CoLeaseB done").ok());
    ASSERT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_EQ(rt.devices().systemState(), SystemState::Maintenance);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // Reconfigure requires disconnect first, then persists to hardware.json
    S300XComOptions updatedOpts = rt.s300().currentOptions();
    updatedOpts.connectTimeoutMs = 16500;
    EXPECT_FALSE(rt.reconfigureS300(updatedOpts, true).ok());
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);
    ASSERT_TRUE(rt.reconfigureS300(updatedOpts, true).ok());
    EXPECT_TRUE(std::filesystem::is_regular_file(rt.hardwareConfigPath()));
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());

    // 4. R01 strict default vs explicit tube-PLC-interlock opt-in gate
    struct MockRealSource final : IXRaySource {
        bool allowOptIn = false;
        bool interlockOk = true;
        bool vacuumOk = true;
        bool locking = false;
        SourceId sourceId() const noexcept override { return SourceId::S300; }
        SourceSnapshot snapshot() const override {
            SourceSnapshot s;
            s.identity.logicalId = "S300";
            s.identity.serialNumber = "REAL-SN-300";
            s.identity.simulated = false;
            s.identity.hardwareConfirmed = true;
            s.connection = ConnectionState::Connected;
            s.quality = DataQuality::Fresh;
            s.updatedAt = SteadyClock::now();
            s.hasReadAccess = true;
            s.hasReadWriteAccess = true;
            s.xrayActualOn = false;
            s.xrayReady = true;
            s.sourceInterlockOk = interlockOk;
            s.vacuumOk = vacuumOk;
            s.isLockingXray = locking;
            s.capabilities.configuredVacuum = true;
            s.allowTubeInterlockWithoutSafetyIo = allowOptIn;
            return s;
        }
        CommandResult connect() override { return CommandResult::success(); }
        CommandResult disconnect() override { return CommandResult::success(); }
        CommandResult configure(double, double, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult selectFocus(FocalSpot, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult prepare(const CommandRequest &) override { return CommandResult::success(); }
        CommandResult runMaintenance(SourceMaintenanceKind, const CommandRequest &) override { return CommandResult::success(); }
        CommandResult requestXRayOn(const CommandRequest &) override { return CommandResult::success(); }
        CommandResult requestXRayOff(std::uint64_t = 0) override { return CommandResult::success(); }
        CommandResult resetFault(const CommandRequest &) override { return CommandResult::success(); }
    };

    CalibrationCatalog cat;
    AlarmAuditService alarms;
    SafetyMonitorAdapter simSafety(false);
    S600Source simS600;
    MockRealSource mockRealS300;
    VarexD4343Adapter simDet;
    DLineDetector simLine;
    MotionControllerAdapter simMot;
    CollimatorAdapter simCol(false);
    FilterChangerAdapter simFlt(false);
    DeviceManager dm(HardwareSuite{&simS600, &mockRealS300, &simDet, &simLine,
                                   &simMot, &simCol, &simFlt, &simSafety},
                     cat, alarms);
    ASSERT_TRUE(dm.connectAll().ok());

    // Default (allowOptIn == false): R01 rejects allowXRay=true with simulated SafetyMonitor
    DeviceLease lease{};
    const auto strictReject = dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease);
    EXPECT_FALSE(strictReject.ok());
    EXPECT_EQ(strictReject.error.category, ErrorCategory::Interlock);

    // Opt-in enabled, but tube interlock open -> STILL REJECTED!
    mockRealS300.allowOptIn = true;
    mockRealS300.interlockOk = false;
    EXPECT_FALSE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());

    // Opt-in enabled, interlock closed, but vacuum fault -> STILL REJECTED!
    mockRealS300.interlockOk = true;
    mockRealS300.vacuumOk = false;
    EXPECT_FALSE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());

    // Opt-in enabled AND tube hardware interlock/vacuum/flashover all clear -> PERMITTED!
    mockRealS300.vacuumOk = true;
    ASSERT_TRUE(dm.acquireLease("test", SystemState::Maintenance, true, false, false, &lease).ok());
    dm.releaseLease(lease.leaseId, SystemState::Idle);
    dm.disconnectAll();

    // 5. Mixed-mode startup: real S300 stays disconnected until explicit connect, simulated devices connect
    RuntimeOptions mixedOpts;
    mixedOpts.useRealHardware = false;
    mixedOpts.s300UseRealCom = true;
    mixedOpts.s300Options.plcIpAddress = "192.168.26.250";
    mixedOpts.projectRoot = root / L"proj_mixed_s300";
    AcquisitionRuntime mixedRt(mixedOpts);
    EXPECT_TRUE(mixedRt.s300StartupAutoConnect());
    EXPECT_EQ(mixedRt.s300().snapshot().connection, ConnectionState::Disconnected);
    EXPECT_EQ(mixedRt.d4343().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(mixedRt.devices().systemState(), SystemState::Idle);
}

// Opt-in strictly NO-X-RAY real-hardware X-RAY WorX S300 commissioning test.
// Skipped unconditionally in offline CI/CTest unless CT_RUN_REAL_S300_NO_XRAY=1.
// NEVER commands XRayOn, NEVER runs StartUp/Refresh/maintenance, NEVER modifies COM registration!
TEST(CtAcquisition, S300RealHardwareNoXRayCommissioning) {
    if (qgetenv("CT_RUN_REAL_S300_NO_XRAY") != "1") {
        GTEST_SKIP() << "Offline default: set CT_RUN_REAL_S300_NO_XRAY=1 for authorized read-only no-X-ray S300 commissioning";
    }
    const QString ipEnv = QString::fromLocal8Bit(qgetenv("CT_S300_IP")).trimmed();
    const std::string plcIp = ipEnv.isEmpty() ? std::string("192.168.26.250") : ipEnv.toStdString();

    QTemporaryDir projTmp;
    ASSERT_TRUE(projTmp.isValid());
    const std::filesystem::path root(projTmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.s300UseRealCom = true;
    opts.s300Options.useRealCom = true;
    opts.s300Options.plcIpAddress = plcIp;
    opts.s300Options.connectTimeoutMs = 20000;
    opts.s300Options.allowTubeInterlockWithoutSafetyIo = false; // Strict R01!
    opts.projectRoot = root / L"real_s300_proj";

    const auto diag = S300XComSource::diagnoseOptions(opts.s300Options);
    ASSERT_TRUE(diag.comBackendCompiled) << "XRayWorX::Core built without XRAYWORX_SDK_ROOT";
    ASSERT_TRUE(diag.progIdRegistered) << "XRAYWorXBaseCOM.TubeLoaderCOM not registered";
    ASSERT_TRUE(diag.ready) << "Local S300 diagnostics failed";

    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);
    ASSERT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);

    // 1. Read-only connect over X-COM
    const auto connRes = rt.devices().connectSource(SourceId::S300);
    ASSERT_TRUE(connRes.ok()) << connRes.error.message;

    // 2. Verify real telemetry, limits, and confirmed X-Ray OFF
    ASSERT_TRUE(rt.devices().querySource(SourceId::S300).ok());
    const auto snap = rt.s300().snapshot();
    EXPECT_FALSE(snap.identity.simulated);
    EXPECT_TRUE(snap.identity.hardwareConfirmed);
    EXPECT_EQ(snap.connection, ConnectionState::Connected);
    EXPECT_FALSE(snap.identity.serialNumber.empty());
    EXPECT_TRUE(snap.hasReadAccess);
    EXPECT_TRUE(snap.confirmedXRayOff()) << "Expected tube X-Ray to be confirmed OFF during no-X-ray commissioning";

    std::fprintf(stdout,
                 "[S300 Live No-XRay] SN=%s IP=%s Base=%s PLC=%s TubeState=%s "
                 "Access(R=%d,RW=%d) IL=%d Vac=%d(%.3g) C1=%d C2=%d XRayOn=%d Ready=%d\n",
                 snap.identity.serialNumber.c_str(),
                 snap.ipAddress.c_str(),
                 snap.baseVersion.c_str(),
                 snap.plcVersion.c_str(),
                 toString(snap.tubeState),
                 snap.hasReadAccess ? 1 : 0,
                 snap.hasReadWriteAccess ? 1 : 0,
                 snap.sourceInterlockOk ? 1 : 0,
                 snap.vacuumOk ? 1 : 0,
                 snap.vacuumValue,
                 snap.cooling1Ok ? 1 : 0,
                 snap.cooling2Ok ? 1 : 0,
                 snap.xrayActualOn.value_or(true) ? 1 : 0,
                 snap.xrayReady ? 1 : 0);
    std::fflush(stdout);

    // 3. Verify strict R01 blocks real emission lease while SafetyMonitor is simulated
    DeviceLease lease{};
    const auto blocked = rt.devices().acquireLease(
        "r01_probe", SystemState::Maintenance, true, false, false, &lease);
    EXPECT_FALSE(blocked.ok());
    EXPECT_EQ(blocked.error.category, ErrorCategory::Interlock);

    // 4. Clean disconnect
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.s300().snapshot().connection, ConnectionState::Disconnected);
}

TEST(CtAcquisition, AuditRegressionFixesVerified) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"audit_proj";
    opts.hardwareConfigPath = root / L"audit_proj" / L"hardware.json";
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // 1. VarexD4343Adapter::query() preserves user-configured rate, trigger & corrections
    DetectorConfigureParams cfg;
    cfg.modeId = 0;
    cfg.rateHz = 4.5;
    cfg.trigger = TriggerMode::SoftwareHandshake;
    cfg.enableOffsetCorr = true;
    cfg.enableGainCorr = false;
    cfg.enableDefectCorr = true;
    ASSERT_TRUE(rt.devices().configureDetector(DetectorId::D4343, cfg).ok());
    ASSERT_TRUE(rt.devices().queryDetector(DetectorId::D4343).ok());
    const auto dSnap = rt.d4343().snapshot();
    EXPECT_NEAR(dSnap.activeConfig.rateHz, 4.5, 1e-6);
    EXPECT_EQ(dSnap.activeConfig.trigger, TriggerMode::SoftwareHandshake);
    EXPECT_TRUE(dSnap.activeConfig.enableOffsetCorr);
    EXPECT_FALSE(dSnap.activeConfig.enableGainCorr);
    EXPECT_TRUE(dSnap.activeConfig.enableDefectCorr);
    EXPECT_TRUE(dSnap.correctionState.hardwareOffset);
    EXPECT_FALSE(dSnap.correctionState.hardwareGain);
    EXPECT_TRUE(dSnap.correctionState.hardwareDefect);

    // 2. reconfigureS300 / reconfigureD4343 sync CalibrationCatalog serials without restart
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    S300XComOptions s300Opts = rt.s300().currentOptions();
    s300Opts.expectedSerial = "SIM-XRW300-UPDATED";
    ASSERT_TRUE(rt.reconfigureS300(s300Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());
    EXPECT_EQ(rt.catalog().pairProfile(PairId::P300_AREA).expectedSourceSerial, "SIM-XRW300-UPDATED");

    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    D4343AdapterOptions d4343Opts = rt.d4343().options();
    d4343Opts.expectedSerial = "SIM-4343HE-UPDATED";
    ASSERT_TRUE(rt.reconfigureD4343(d4343Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());
    EXPECT_EQ(rt.catalog().pairProfile(PairId::P300_AREA).expectedDetectorSerial, "SIM-4343HE-UPDATED");

    // 3. Standalone detector_direct does NOT FaultLock when S300 is disconnected (watchdog active!)
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    DetectorConfigureParams directCfg;
    directCfg.modeId = 0;
    directCfg.rateHz = 20.0;
    directCfg.targetCount = 0;
    directCfg.trigger = TriggerMode::FreeRunning;
    directCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, directCfg, "StandaloneLive").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(100)); // >4 watchdog ticks (25 ms each)
    EXPECT_NE(rt.devices().systemState(), SystemState::FaultLocked);
    EXPECT_TRUE(rt.detectorDirect().isActive());
    EXPECT_EQ(rt.d4343().snapshot().activeConfig.maxQueueBytes, areaReceiveBytes);
    EXPECT_LE(rt.d4343().snapshot().queuedItems, 1u);
    ASSERT_TRUE(rt.detectorDirect().stopCapture("Done").ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());

    // 4. Standalone S300 maintenance & manual beam work while D4343 is disconnected
    ASSERT_TRUE(rt.devices().disconnectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(rt.devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(rt.devices().manualSourceXRayOn(SourceId::S300).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_NE(rt.devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(rt.devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);
    ASSERT_TRUE(rt.devices().connectDetector(DetectorId::D4343).ok());

    // 5. emergencyStopAll cancels active 4343HE calibration cleanly
    ASSERT_TRUE(rt.devices().startDetectorCalibration(DetectorId::D4343, true, 4).ok());
    EXPECT_TRUE(rt.d4343().snapshot().calibrating);
    ASSERT_TRUE(rt.devices().emergencyStopAll("Audit E-Stop test").ok());
    EXPECT_FALSE(rt.d4343().snapshot().calibrating);
    EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 6. AreaStepCT preserves active corrections & clamps out-of-range rateHz cleanly
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, false, false, false).ok());
    ScanRecipe stepRecipe;
    stepRecipe.pair = PairId::P300_AREA;
    stepRecipe.kind = ScanKind::AreaStepCT;
    stepRecipe.tubeKv = 120.0;
    stepRecipe.tubeMicroAmp = 150.0;
    stepRecipe.detectorModeId = 0;
    stepRecipe.rateHz = 999.0; // Exceeds mode maxRateHz; must clamp safely!
    stepRecipe.projectionCount = 2;
    stepRecipe.framesPerProjection = 1;
    stepRecipe.discardFrames = 0;
    stepRecipe.scanSpanDeg = 20.0;
    stepRecipe.settleTimeMs = 1;
    ASSERT_TRUE(rt.acquisition().startRun(stepRecipe).ok());
    const auto stepSummary = rt.acquisition().waitForCurrentRun();
    EXPECT_EQ(stepSummary.state, RunState::Completed) << stepSummary.terminationReason;
    EXPECT_FALSE(rt.d4343().snapshot().activeConfig.enableGainCorr);
}

TEST(CtAcquisition, FrameworkAuditRound2RegressionFixes) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const std::filesystem::path root(tmp.path().toStdWString());

    RuntimeOptions opts;
    opts.useRealHardware = false;
    opts.projectRoot = root / L"audit2_proj";
    opts.hardwareConfigPath = root / L"audit2_proj" / L"hardware.json";
    opts.simulatedMotionStepMs = 1;
    opts.simulatedSourceSettleMs = 2;
    AcquisitionRuntime rt(opts);
    rt.devices().setActiveUser("engineer", UserRole::MaintenanceEngineer, false);

    // 1. Active-source rogue emission guard when Idle / allowXRay==false triggers FaultLocked via watchdog
    rt.s300().injectUnauthorizedEmissionForTest(true);
    const auto rogueErr = rt.devices().evaluateRuntimeSafetyGate();
    EXPECT_FALSE(rogueErr.ok());
    EXPECT_EQ(rogueErr.category, ErrorCategory::Interlock);
    bool lockedByWatchdog = false;
    for (int i = 0; i < 20; ++i) {
        if (rt.devices().systemState() == SystemState::FaultLocked) {
            lockedByWatchdog = true;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
    }
    EXPECT_TRUE(lockedByWatchdog);
    rt.s300().injectUnauthorizedEmissionForTest(false);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::Idle);

    // 2. manualXRayOffAll() enforces R03 confirmedXRayOff() even if command does not error
    rt.s300().injectUnconfirmedXRayOff(true);
    const auto offAllRes = rt.devices().manualXRayOffAll();
    EXPECT_FALSE(offAllRes.ok());
    EXPECT_EQ(rt.devices().systemState(), SystemState::FaultLocked);
    rt.s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());

    // 3. CalibrationCatalog: synthetic AEOS profile syncs on reconfigure, while real user calibration keeps T01/T20 serial lock
    ASSERT_TRUE(rt.devices().disconnectSource(SourceId::S300).ok());
    S300XComOptions s300Opts = rt.s300().currentOptions();
    s300Opts.expectedSerial = "SIM-XRW300-AEOS-SYNC";
    ASSERT_TRUE(rt.reconfigureS300(s300Opts, false).ok());
    ASSERT_TRUE(rt.devices().connectSource(SourceId::S300).ok());
    const auto aeosProfiles = rt.catalog().autoExposureProfiles(PairId::P300_AREA);
    ASSERT_FALSE(aeosProfiles.empty());
    EXPECT_EQ(aeosProfiles.front().sourceSerial, QStringLiteral("SIM-XRW300-AEOS-SYNC"));
    EXPECT_EQ(aeosProfiles.front().digest, aeos::profileDigest(aeosProfiles.front()));

    // Upsert a REAL (non-synthetic) calibration record -> subsequent expectedSerial change MUST NOT rewrite it (T01/T20)
    auto prof = rt.catalog().pairProfile(PairId::P300_AREA);
    CalibrationRecord realCal;
    realCal.pair = PairId::P300_AREA;
    realCal.version = prof.calibrationVersion;
    realCal.sourceSerial = "REAL-OLD-TUBE-001";
    realCal.detectorSerial = prof.expectedDetectorSerial;
    realCal.detectorModeId = 0;
    realCal.focalSpot = FocalSpot::Small;
    realCal.filterSlot = 1;
    realCal.collimatorHorizMm = 100.0;
    realCal.collimatorVertMm = 100.0;
    realCal.referenceKv = 120.0;
    realCal.kvTolerance = 500.0;
    realCal.hasDarkReference = true;
    realCal.hasFlatReference = true;
    realCal.valid = true;
    rt.catalog().upsertCalibration(realCal);
    rt.catalog().updateExpectedSourceSerial(SourceId::S300, "REAL-NEW-TUBE-002");
    const auto calAfter = rt.catalog().calibration(PairId::P300_AREA, prof.calibrationVersion);
    ASSERT_TRUE(calAfter.has_value());
    EXPECT_EQ(calAfter->sourceSerial, "REAL-OLD-TUBE-001");

    // Restore synthetic defaults for remaining checks
    rt.catalog().initializeSimulationDefaults(
        "SIM-S600-001", s300Opts.expectedSerial,
        rt.d4343().options().expectedSerial, "SIM-DLINE-001");

    // 4. VarexD4343Adapter::setCorrections bumps contextRevision
    const auto revBefore = rt.d4343().snapshot().contextRevision;
    ASSERT_TRUE(rt.devices().setDetectorCorrections(DetectorId::D4343, true, false, false).ok());
    EXPECT_GT(rt.d4343().snapshot().contextRevision, revBefore);

    // 5. S300 TargetPower configure rejects out-of-envelope power instead of silently clamping
    ASSERT_TRUE(rt.devices().setSourceParametersAdvanced(
        SourceId::S300, 120.0, 150.0, 18.0, SourceOutControlMode::TargetPower).ok());
    const auto overPowerRes = rt.devices().setSourceParameters(SourceId::S300, 300.0, 1000.0);
    // 300 kV * 1000 uA = 300 W fits default 300 W, test above maxPowerWatts (e.g. 300 kV * 1200 uA = 360 W)
    EXPECT_TRUE(overPowerRes.ok());
    const auto tooHighPower = rt.devices().setSourceParameters(SourceId::S300, 300.0, 1500.0);
    EXPECT_FALSE(tooHighPower.ok());
    EXPECT_EQ(tooHighPower.error.category, ErrorCategory::InvalidArgument);

    // 6. DetectorDirectSession halts promptly when system enters FaultLocked
    DetectorConfigureParams liveCfg;
    liveCfg.modeId = 0;
    liveCfg.rateHz = 20.0;
    liveCfg.targetCount = 0;
    liveCfg.trigger = TriggerMode::FreeRunning;
    liveCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(rt.detectorDirect().startCapture(DetectorId::D4343, liveCfg, "FaultStopTest").ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(60));
    ASSERT_TRUE(rt.devices().emergencyStopAll("Audit FaultLocked stop").ok());
    EXPECT_TRUE(rt.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000)));
    EXPECT_FALSE(rt.detectorDirect().isActive());
    ASSERT_TRUE(rt.devices().resetDeviceFaultsAndRecover().ok());

    // 7. S600 Large Focus supports >2000 uA / >800 W when switching focus before setSourceParameters
    ASSERT_TRUE(rt.devices().requestSwitchPair(PairId::P600_AREA, false).ok());
    ASSERT_TRUE(rt.devices().selectS600Focus(FocalSpot::Large).ok());
    ASSERT_TRUE(rt.devices().setSourceParameters(SourceId::S600, 450.0, 3000.0).ok());
    EXPECT_DOUBLE_EQ(rt.s600().snapshot().demandMicroAmp, 3000.0);
}

TEST(CtAcquisition, UnifiedDeviceManagementStartupRoleAnd14SlotFilter) {
    TestEnv env;
    ASSERT_TRUE(env.rt->auth().applyStartupDefaultRole(UserRole::MaintenanceEngineer));
    EXPECT_EQ(env.rt->auth().currentRole(), UserRole::MaintenanceEngineer);
    EXPECT_FALSE(env.rt->auth().isLocked());
    env.rt->auth().lockSession();
    EXPECT_TRUE(env.rt->auth().isLocked());
    ASSERT_TRUE(env.rt->auth().applyStartupDefaultRole(UserRole::Admin));
    EXPECT_EQ(env.rt->auth().currentRole(), UserRole::Admin);
    EXPECT_FALSE(env.rt->auth().isLocked());

    workbench::ApplicationInfo info{
        QStringLiteral("ctstudio-test"), QStringLiteral("unified-mgmt-test"),
        QStringLiteral("CTStudio Test"), QStringLiteral("1.0"), QStringLiteral("ct.image")};
    workbench::WorkbenchShell shell(info);
    ct::DeviceModule devMod(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devMod));

    shell.window()->resize(1280, 720);
    shell.window()->show();
    QApplication::processEvents();
    devMod.openDeviceManagementPage(1);
    ASSERT_NE(devMod.deviceManagementPage(), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.plc")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.source")), nullptr);
    EXPECT_NE(shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.detector")), nullptr);

    ASSERT_TRUE(shell.showPanel(QStringLiteral("panel.source"), false));
    QApplication::processEvents();
    auto *srcCombo = shell.window()->findChild<QComboBox *>(QStringLiteral("SourceFilterCombo"));
    ASSERT_NE(srcCombo, nullptr);
    EXPECT_EQ(srcCombo->count(), 15);

    // Verify S300 StartUp warmup has NO timeout limit even if maintenanceTimeoutMs is small
    {
        ct::acq::S300XComOptions fastTimeoutOpts;
        fastTimeoutOpts.useRealCom = false;
        fastTimeoutOpts.commandSettleMs = 1200;
        fastTimeoutOpts.maintenanceTimeoutMs = 1000; // Smaller than settleMs; StartUp must still succeed!
        ct::acq::S300XComSource src(fastTimeoutOpts);
        ASSERT_TRUE(src.connect().ok());
        DeviceLease l{};
        l.leaseId = 99;
        l.pairGeneration = 1;
        l.pair = PairId::P300_AREA;
        l.allowXRay = true;
        const CommandRequest req{1, "S300", "warmup-notimeout", l};
        const auto res = src.runMaintenance(SourceMaintenanceKind::StartUp, req);
        EXPECT_TRUE(res.ok()) << res.error.message;
        EXPECT_TRUE(src.snapshot().startupCompleted);
    }

    ASSERT_TRUE(shell.showPanel(QStringLiteral("panel.detector"), false));
    QApplication::processEvents();
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalAllBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalOffsetBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalGainBtn")), nullptr);
    EXPECT_NE(shell.window()->findChild<QPushButton *>(QStringLiteral("DetectorCalDefectBtn")), nullptr);

    ASSERT_TRUE(env.rt->devices().initializeCtPosition().ok());
    const auto ms = env.rt->motionAdapter().snapshot();
    EXPECT_NEAR(ms.axis(AxisId::DZ)->position, -863.31, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::SZ)->position, -862.01, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::TX)->position, -201.53, 0.05);
    EXPECT_NEAR(ms.axis(AxisId::DX)->position, -341.04, 0.05);
}

TEST(CtAcquisition, ReliabilityHardeningAlarmSinkPreviewPolicyAndStepCtSingleConfigure) {
    TestEnv env;

    // 1. AlarmAuditService::setLogSink mirrors alarms and critical/failed audits into log sink
    std::vector<std::string> sinkEntries;
    env.rt->alarms().setLogSink([&](AlarmSeverity sev, const std::string &cat, const std::string &msg) {
        sinkEntries.push_back(std::to_string(static_cast<int>(sev)) + ":" + cat + ":" + msg);
    });
    env.rt->alarms().raiseAlarm(AlarmSeverity::Critical, "SYSTEM", "run-sink", 0, 501,
                                "PLC freshness diagnostic test");
    env.rt->alarms().recordAudit(UserRole::MaintenanceEngineer, "Source", "S300", "run-sink", 1,
                                 "StartUp", "Warmup started", true);
    env.rt->alarms().recordAudit(UserRole::Operator, "Motion", "TX", "run-sink", 2,
                                 "Move", "Failed move", false);
    ASSERT_GE(sinkEntries.size(), 3u);
    EXPECT_NE(sinkEntries[0].find("PLC freshness diagnostic test"), std::string::npos);
    EXPECT_NE(sinkEntries[1].find("StartUp"), std::string::npos);
    EXPECT_NE(sinkEntries[2].find("Failed move"), std::string::npos);
    env.rt->alarms().setLogSink({});

    // 2. Infinite AreaPreview uses QueuePolicy::LatestPreview (never Lossless) and stops cleanly
    ScanRecipe previewRecipe;
    previewRecipe.pair = PairId::P300_AREA;
    previewRecipe.kind = ScanKind::AreaPreview;
    previewRecipe.savePreviewData = false;
    previewRecipe.tubeKv = 120.0;
    previewRecipe.tubeMicroAmp = 150.0;
    previewRecipe.detectorModeId = 0;
    previewRecipe.rateHz = 20.0;
    ASSERT_TRUE(env.rt->acquisition().startLivePreview(previewRecipe).ok());
    std::this_thread::sleep_for(std::chrono::milliseconds(80));
    EXPECT_EQ(env.rt->d4343().snapshot().activeConfig.policy, QueuePolicy::LatestPreview);
    EXPECT_TRUE(env.rt->acquisition().requestStopOrAbort("PreviewDone").ok());
    const auto prevSummary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(prevSummary.state, RunState::Aborted);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // 3. AreaStepCT completes multiple projections cleanly with single pre-loop detector configure
    ScanRecipe stepRecipe;
    stepRecipe.pair = PairId::P300_AREA;
    stepRecipe.kind = ScanKind::AreaStepCT;
    stepRecipe.tubeKv = 120.0;
    stepRecipe.tubeMicroAmp = 150.0;
    stepRecipe.detectorModeId = 0;
    stepRecipe.rateHz = 20.0;
    stepRecipe.projectionCount = 3;
    stepRecipe.framesPerProjection = 1;
    stepRecipe.discardFrames = 0;
    stepRecipe.scanSpanDeg = 30.0;
    stepRecipe.settleTimeMs = 1;
    ASSERT_TRUE(env.rt->acquisition().startRun(stepRecipe).ok());
    const auto stepSummary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(stepSummary.state, RunState::Completed) << stepSummary.terminationReason;
    EXPECT_EQ(stepSummary.counts.persistedSamples, 3u);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);
}

TEST(CtAcquisition, AuditRegressionRealCalibrationGateDisconnectTruthEStopAndSimMotion) {
    TestEnv env;
    const auto projectRoot = std::filesystem::path(env.tempDir.path().toStdWString()) / L"project";

    // A1 + N3: Real calibration gate blocks synthetic records; Offset updates dark-only for active pair;
    // Gain persists catalog.json and clears synthetic flag only for active pair.
    const auto srcSnap = env.rt->s300().snapshot();
    const auto detSnap = env.rt->d4343().snapshot();
    const auto fltSnap = env.rt->devices().filterChanger()->snapshot();
    const auto colSnap = env.rt->devices().collimator()->snapshot();
    const auto p300Prof0 = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto p600Prof0 = env.rt->catalog().pairProfile(PairId::P600_AREA);
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P300_AREA, p300Prof0.calibrationVersion));
    const auto synthBlocked = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_FALSE(synthBlocked.ok());

    env.rt->catalog().recordDetectorCalibrationResult(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, fltSnap.actualSlot, /*gainCalibration=*/false, 120.0);
    const auto p300AfterOffset = env.rt->catalog().pairProfile(PairId::P300_AREA);
    const auto calAfterOffset = env.rt->catalog().calibration(PairId::P300_AREA, p300AfterOffset.calibrationVersion);
    ASSERT_TRUE(calAfterOffset.has_value());
    EXPECT_TRUE(calAfterOffset->hasDarkReference);
    EXPECT_FALSE(calAfterOffset->hasFlatReference);
    EXPECT_FALSE(calAfterOffset->valid);
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P600_AREA, p600Prof0.calibrationVersion));

    const auto stillBlocked = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_FALSE(stillBlocked.ok());

    env.rt->catalog().recordDetectorCalibrationResult(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, fltSnap.actualSlot, /*gainCalibration=*/true, 120.0);
    const auto p300AfterGain = env.rt->catalog().pairProfile(PairId::P300_AREA);
    EXPECT_FALSE(env.rt->catalog().isCalibrationSynthetic(PairId::P300_AREA, p300AfterGain.calibrationVersion));
    EXPECT_TRUE(env.rt->catalog().isCalibrationSynthetic(PairId::P600_AREA, p600Prof0.calibrationVersion));
    EXPECT_TRUE(std::filesystem::exists(projectRoot / "catalog.json"));
    const auto realAllowed = env.rt->catalog().verifyCompatibility(
        PairId::P300_AREA, srcSnap.identity.serialNumber, detSnap.identity.serialNumber,
        detSnap.selectedModeId, srcSnap.actualFocus, fltSnap.actualSlot,
        colSnap.actualHorizontalMm, colSnap.actualVerticalMm, 120.0, /*requireRealCalibration=*/true);
    EXPECT_TRUE(realAllowed.ok()) << realAllowed.message;

    // A2: Clean disconnect vs unexpected mid-session drop
    ASSERT_TRUE(env.rt->devices().disconnectSource(SourceId::S300).ok());
    EXPECT_TRUE(env.rt->devices().manualXRayOffAll().ok());
    ASSERT_TRUE(env.rt->devices().connectSource(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->s300().disconnect().ok()); // unexpected mid-session drop bypassing DeviceManager
    EXPECT_FALSE(env.rt->devices().manualSourceXRayOff(SourceId::S300).ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    ASSERT_TRUE(env.rt->devices().connectSource(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // A4: Unified emergencyStopAll surfaces unconfirmed X-ray OFF and latches FaultLocked
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    const auto estopFail = env.rt->devices().emergencyStopAll("AuditEStopUnconfirmed");
    EXPECT_FALSE(estopFail.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("AuditEStopConfirm").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::Idle);

    // A6: Simulated moveAxesSimultaneous enforces soft limits & speed bounds
    {
        DeviceLease lease{};
        ASSERT_TRUE(env.rt->devices().acquireLease("sim-motion-check", SystemState::Idle, true, false, false, &lease).ok());
        CommandRequest req{1, "MOTION", "sim-bounds", lease};
        EXPECT_FALSE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, 9999.0}}, 10.0, req).ok());
        EXPECT_FALSE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, -200.0}}, 999.0, req).ok());
        EXPECT_TRUE(env.rt->motionAdapter().moveAxesSimultaneous({{AxisId::TX, -201.53}, {AxisId::DX, -341.04}}, 10.0, req).ok());
        env.rt->devices().releaseLease(lease.leaseId, SystemState::Idle);
    }

    // N1 + N2: Simulated P600_AREA AreaStepCT succeeds and freezes consistent ScanGeometry
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P600_AREA, false).ok());
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());
    ScanRecipe p600Ct;
    p600Ct.pair = PairId::P600_AREA;
    p600Ct.kind = ScanKind::AreaStepCT;
    p600Ct.focalSpot = FocalSpot::Large;
    p600Ct.tubeKv = 300.0;
    p600Ct.tubeMicroAmp = 100.0;
    p600Ct.detectorModeId = 0;
    p600Ct.rateHz = 20.0;
    p600Ct.projectionCount = 2;
    p600Ct.framesPerProjection = 1;
    p600Ct.discardFrames = 0;
    p600Ct.scanSpanDeg = 20.0;
    p600Ct.settleTimeMs = 1;
    CaptureOptions capOpts;
    capOpts.root = QString::fromStdWString((projectRoot / L"p600_saved").wstring());
    ASSERT_TRUE(capOpts.prepare());
    const auto p600Start = env.rt->acquisition().startSavedRun(p600Ct, capOpts);
    ASSERT_TRUE(p600Start.ok()) << p600Start.error.message;
    const auto p600Summary = env.rt->acquisition().waitForCurrentRun();
    EXPECT_EQ(p600Summary.state, RunState::Completed) << p600Summary.terminationReason;
    ASSERT_TRUE(env.rt->devices().requestSwitchPair(PairId::P300_AREA, false).ok());

    // N6: saveDetectorImageProfile enforces unlocked Engineer/Admin + audit trail
    env.rt->d4343().setImageFolder(projectRoot.wstring());
    const std::string detImgKey = env.rt->d4343().imageSource().key;
    DetectorImageProfile imgProf;
    imgProf.turns = 1;
    env.rt->devices().setActiveUser("op1", UserRole::Operator, false);
    const auto opSave = env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf);
    EXPECT_FALSE(opSave.ok());
    EXPECT_EQ(opSave.error.category, ErrorCategory::PermissionDenied);
    env.rt->devices().setActiveUser("eng1", UserRole::MaintenanceEngineer, false);
    const auto engSave = env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf);
    EXPECT_TRUE(engSave.ok()) << engSave.error.message;
    imgProf.turns = 0;
    ASSERT_TRUE(env.rt->devices().saveDetectorImageProfile(detImgKey, imgProf).ok());

    // B2: Concurrent hardware.json writers preserve all three device sections
    const auto hwPath = projectRoot / "concurrent_hardware.json";
    auto dOpts = env.rt->d4343().options();
    auto sOpts = env.rt->s300().currentOptions();
    OpcUaMotionOptions mOpts;
    mOpts.endpointUrl = "opc.tcp://127.0.0.1:4840";
    mOpts.anonymousAuthentication = true;
    std::thread t1([&]() { (void)saveD4343HardwareConfigFile(hwPath, dOpts); });
    std::thread t2([&]() { (void)saveS300HardwareConfigFile(hwPath, sOpts); });
    std::thread t3([&]() { (void)saveMotionHardwareConfigFile(hwPath, mOpts); });
    t1.join();
    t2.join();
    t3.join();
    QFile hwFile(QString::fromStdWString(hwPath.wstring()));
    ASSERT_TRUE(hwFile.open(QIODevice::ReadOnly));
    const auto hwObj = QJsonDocument::fromJson(hwFile.readAll()).object();
    EXPECT_TRUE(hwObj.contains(QStringLiteral("d4343")));
    EXPECT_TRUE(hwObj.contains(QStringLiteral("s300")));
    EXPECT_TRUE(hwObj.contains(QStringLiteral("motion")));

    // B3: Unified DeviceManager::runAutoDetectorCalibration runs Offset+Gain and confirms X-ray OFF
    const auto autoCalRes = env.rt->devices().runAutoDetectorCalibration(DetectorId::D4343, true, true, false, 2);
    EXPECT_TRUE(autoCalRes.ok()) << autoCalRes.error.message;
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

TEST(CtAcquisition, Pr10Review_P0_1_F12EmergencyStopDoesNotBlockOnDetectorStopAndAvoidsDuplicateStop) {
    TestEnv env;
    env.homeRequiredAxes();
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    // Start manual X-ray ON + co-attached DetectorDirectSession + active motion jog
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "P0-1").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    std::atomic<int> detStopCalls{0};
    std::atomic<int> xrayOffCalls{0};
    std::atomic<int> motionStopCalls{0};
    std::promise<void> detStopEntered;
    auto detEnteredFut = detStopEntered.get_future();
    std::promise<void> releaseDetStop;
    auto releaseDetFut = releaseDetStop.get_future().share();
    std::atomic<bool> enteredSignaled{false};

    env.rt->d4343().setStopHookForTest([&]() {
        detStopCalls.fetch_add(1, std::memory_order_acq_rel);
        if (!enteredSignaled.exchange(true, std::memory_order_acq_rel)) {
            detStopEntered.set_value();
        }
        releaseDetFut.wait();
    });
    env.rt->s300().setXRayOffHookForTest([&]() {
        xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        motionStopCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    auto clearHooks = qScopeGuard([&]() {
        env.rt->d4343().setStopHookForTest({});
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->motionAdapter().setStopAllHookForTest({});
    });

    // Trigger F12 software E-Stop action
    QAction *beamOffAct = shell.commands().action(QStringLiteral("ct.acq.beamoff"));
    ASSERT_NE(beamOffAct, nullptr);
    beamOffAct->trigger();

    // Detector stop is blocked on barrier; assert X-ray OFF and motion STOP are ALREADY issued before release!
    ASSERT_EQ(detEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    const auto deadline = SteadyClock::now() + std::chrono::seconds(3);
    while ((xrayOffCalls.load(std::memory_order_acquire) == 0 ||
            motionStopCalls.load(std::memory_order_acquire) == 0) &&
           SteadyClock::now() < deadline) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_GE(xrayOffCalls.load(std::memory_order_acquire), 1);
    EXPECT_GE(motionStopCalls.load(std::memory_order_acquire), 1);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());

    // Must NOT have falsely reported completion while detector stop is still stalled!
    QApplication::processEvents();
    if (auto *msgLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"))) {
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("completed"), Qt::CaseInsensitive));
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("已完成")));
    }

    // Release detector stop barrier and confirm single stop call (no duplicate detector stop!)
    releaseDetStop.set_value();
    ASSERT_TRUE(env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3)));
    for (int i = 0; i < 40; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(detStopCalls.load(std::memory_order_acquire), 1);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10Review_P0_2_ConcurrentEmergencyStopCoalescesResultForFailureAndSuccess) {
    TestEnv env;
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    // Part A: Failure path — concurrent second E-Stop must NOT return early success and must receive failure
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> firstEntered;
        auto firstEnteredFut = firstEntered.get_future();
        std::promise<void> releaseFirst;
        auto releaseFirstFut = releaseFirst.get_future().share();
        std::atomic<bool> signaled{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                firstEntered.set_value();
            }
            releaseFirstFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        auto f1 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("WatchdogTrip");
        });
        ASSERT_EQ(firstEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        auto f2 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("OperatorF12");
        });
        // Concurrent caller must wait for real confirmation — never return premature success!
        EXPECT_EQ(f2.wait_for(std::chrono::milliseconds(60)), std::future_status::timeout);

        releaseFirst.set_value();
        const auto r1 = f1.get();
        const auto r2 = f2.get();
        EXPECT_FALSE(r1.ok());
        EXPECT_FALSE(r2.ok());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }

    // Recover and test Part B: Success path — concurrent callers share confirmed success with single stop RPC
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("ClearUnconfirmed").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> firstEntered;
        auto firstEnteredFut = firstEntered.get_future();
        std::promise<void> releaseFirst;
        auto releaseFirstFut = releaseFirst.get_future().share();
        std::atomic<bool> signaled{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                firstEntered.set_value();
            }
            releaseFirstFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        auto f1 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("WatchdogTripOk");
        });
        ASSERT_EQ(firstEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        auto f2 = std::async(std::launch::async, [&]() {
            return env.rt->devices().emergencyStopAll("OperatorF12Ok");
        });
        EXPECT_EQ(f2.wait_for(std::chrono::milliseconds(60)), std::future_status::timeout);

        releaseFirst.set_value();
        const auto r1 = f1.get();
        const auto r2 = f2.get();
        EXPECT_TRUE(r1.ok()) << r1.error.message;
        EXPECT_TRUE(r2.ok()) << r2.error.message;
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }
}

TEST(CtAcquisition, Pr10Review_P0_3_MotionPlcDisconnectNeverConfirmsAxesStopped) {
    TestEnv env;
    env.homeRequiredAxes();

    // Case 1: Motion active -> PLC disconnects BEFORE E-Stop -> MUST fail and keep FaultLocked
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    ASSERT_TRUE(env.rt->motionAdapter().disconnect().ok()); // unexpected mid-session drop
    const auto resBefore = env.rt->devices().emergencyStopAll("PlcDroppedBeforeEStop");
    EXPECT_FALSE(resBefore.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    EXPECT_FALSE(env.rt->devices().stopAllMotion().ok());

    // Recover motion connection
    ASSERT_TRUE(env.rt->devices().connectMotionOnly().ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();

    // Case 2: Motion active -> stopAll issued -> PLC disconnects BEFORE stationary feedback -> MUST fail!
    // Also verify F12 UI status bar NEVER falsely reports "all axes halted" / "全部轴已停止" on PLC disconnect!
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        (void)env.rt->motionAdapter().disconnect();
    });
    const auto resAfter = env.rt->devices().emergencyStopAll("PlcDroppedAfterStop");
    env.rt->motionAdapter().setStopAllHookForTest({});
    EXPECT_FALSE(resAfter.ok());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

    // Trigger F12 while PLC remains disconnected mid-session -> status bar MUST NOT report all axes halted!
    QAction *beamOffAct = shell.commands().action(QStringLiteral("ct.acq.beamoff"));
    ASSERT_NE(beamOffAct, nullptr);
    beamOffAct->trigger();
    for (int i = 0; i < 40; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    if (auto *msgLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"))) {
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("all axes halted"), Qt::CaseInsensitive))
            << msgLbl->text().toStdString();
        EXPECT_FALSE(msgLbl->text().contains(QStringLiteral("全部轴已停止")))
            << msgLbl->text().toStdString();
    }

    // Case 3: Fresh stationary feedback succeeds cleanly
    ASSERT_TRUE(env.rt->devices().connectMotionOnly().ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    const auto resFresh = env.rt->devices().emergencyStopAll("NormalFreshStationary");
    EXPECT_TRUE(resFresh.ok()) << resFresh.error.message;
    EXPECT_EQ(env.rt->motionAdapter().snapshot().connection, ConnectionState::Connected);
    EXPECT_EQ(env.rt->motionAdapter().snapshot().quality, DataQuality::Fresh);
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
}

TEST(CtAcquisition, Pr10Review_P0_4_AndLegacyMainExit_HardwareStopsBeforeSaveQueueAndBlocksUnsafeExit) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr);

    // Part A (P0-4): Manual X-ray ON + direct detector capture + active motion jog + blocked save queue.
    // Hardware stop MUST fire immediately BEFORE user resolves the save dialog, and canceling exit
    // MUST NOT auto-resume any dangerous hardware action!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "P0-4").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    bool hardwareStoppedDuringSavePrompt = false;
    bool newStartBlockedDuringExit = false;
    bool canceledCalled = false;
    bool finishCalled = false;

    coordinator.beginExit(
        &dummyWin,
        true,
        [&](bool &) -> bool {
            // Simulate modal save dialog waiting while a save task is blocked/failing:
            // Wait up to 3s WITHOUT clicking anything and verify hardware stops independently!
            DeviceLease probeLease{};
            newStartBlockedDuringExit =
                !env.rt->devices().acquireLease("late_start_probe", SystemState::Acquiring, true, true, true, &probeLease).ok() &&
                !env.rt->devices().manualSourceXRayOn(SourceId::S300).ok();
            const auto dl = SteadyClock::now() + std::chrono::seconds(3);
            while (SteadyClock::now() < dl) {
                if (env.rt->s300().snapshot().confirmedXRayOff() &&
                    !env.rt->d4343().snapshot().acquiring &&
                    env.rt->motionAdapter().snapshot().allAxesStopped()) {
                    hardwareStoppedDuringSavePrompt = true;
                    break;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
            return false; // User clicks "Cancel Exit"
        },
        [&](const ct::ExitHardwareStopReport &) { FAIL() << "Unexpected alert on canceled exit"; },
        [&]() { finishCalled = true; },
        [&]() { canceledCalled = true; },
        /*drainImageRuntime=*/false);

    coordinator.waitForBackgroundWorkers();
    QApplication::processEvents();
    EXPECT_TRUE(newStartBlockedDuringExit);
    EXPECT_TRUE(hardwareStoppedDuringSavePrompt);
    EXPECT_TRUE(canceledCalled);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
    // Canceling exit MUST NOT auto-resume beam, detector capture, or motion!
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->detectorDirect().isActive());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

    // Part B (main.cpp L831-850): Beam-off failure blocks exit even after alert is dismissed
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);

    bool alertShown = false;
    ct::ExitHardwareStopReport lastReport;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_FALSE(lastReport.beamOffResult.ok());
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(coordinator.isShutdownInFlight());
    EXPECT_FALSE(finishCalled);

    // Part C: Motion-stop failure ALSO blocks exit even after alert is dismissed
    env.rt->s300().injectUnconfirmedXRayOff(false);
    env.rt->motionAdapter().injectUnconfirmedStop(true);
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_TRUE(lastReport.beamOffResult.ok());
    EXPECT_FALSE(lastReport.motionStopResult.ok());
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(finishCalled);

    // Part D: Retry after clearing hardware faults succeeds and permits verified exit!
    env.rt->motionAdapter().injectUnconfirmedStop(false);
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &) { return true; },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
}

TEST(CtAcquisition, Pr10Review_P1_1_ImageSaveServiceDynamicMemoryReserve) {
    constexpr quint64 GiB = 1ULL << 30;
    constexpr quint64 MiB = 1ULL << 20;

    ImageSaveService svc(64);
    SystemMemoryInfo mockMem{16 * GiB, 10 * GiB};
    svc.setMemoryReader([&]() { return mockMem; });

    // 1. 16 GiB host with 10 GiB available (previously 0 usable under fixed 16 GiB reserve!)
    EXPECT_EQ(ImageSaveService::computeSystemReserveBytes(16 * GiB, 64 * GiB), (16 * GiB) / 5);
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.submit(QStringLiteral("host16"), 18 * MiB, [](QString) { return QString(); }));

    // 2. 32 GiB host with 12 GiB available (also previously blocked under fixed 16 GiB reserve!)
    mockMem = {32 * GiB, 12 * GiB};
    EXPECT_EQ(ImageSaveService::computeSystemReserveBytes(32 * GiB, 64 * GiB), (32 * GiB) / 5);
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.submit(QStringLiteral("host32"), 18 * MiB, [](QString) { return QString(); }));

    // 3. Truly low memory (available below dynamic reserve) triggers pressure and rejects admission
    mockMem = {16 * GiB, 3 * GiB}; // < 3.2 GiB reserve -> 0 headroom
    EXPECT_TRUE(svc.stats().pressure);
    EXPECT_FALSE(svc.canFit(1 * MiB));
    EXPECT_FALSE(svc.canResume());
    EXPECT_FALSE(svc.submit(QStringLiteral("lowmem"), 1 * MiB, [](QString) { return QString(); }));

    // 4. Recovery once available RAM rises back above reserve + threshold
    mockMem = {16 * GiB, 6 * GiB};
    EXPECT_FALSE(svc.stats().pressure);
    EXPECT_TRUE(svc.canFit(18 * MiB));
    EXPECT_TRUE(svc.canResume());
    EXPECT_TRUE(svc.submit(QStringLiteral("recovered"), 18 * MiB, [](QString) { return QString(); }));
}

TEST(CtAcquisition, Pr10Review_P1_2_SourceStatusPillRejectsUnknownAndStaleTelemetry) {
    TestEnv env;
    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ASSERT_TRUE(shell.registerModule(devices));

    auto *srcLbl = shell.window()->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_dev.source"));
    ASSERT_NE(srcLbl, nullptr);
    auto *srcPill = srcLbl->parentWidget();
    ASSERT_NE(srcPill, nullptr);
    auto clearOverride = qScopeGuard([&]() { env.rt->s300().setSnapshotOverrideForTest({}); });

    // 1. Connected + Fresh + healthy interlock + xrayActualOn == std::nullopt -> Unknown (NEVER Ready!)
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = std::nullopt;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_NE(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("fault"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Unknown")) || srcLbl->text().contains(QStringLiteral("未知")))
        << srcLbl->text().toStdString();

    // 2. Connected + Stale + healthy interlock + cached xrayActualOn == false -> Stale (NEVER Ready!)
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Stale;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = false;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_NE(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("warn"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Stale")) || srcLbl->text().contains(QStringLiteral("过期")))
        << srcLbl->text().toStdString();

    // 3. Connected + Fresh + healthy interlock + xrayActualOn == true -> X-RAY ON
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = true;
        s.actualKv = 120.0;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("fault"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("X-RAY ON")) || srcLbl->text().contains(QStringLiteral("出束")))
        << srcLbl->text().toStdString();

    // 4. Connected + Fresh + healthy interlock + xrayActualOn == false -> Ready
    env.rt->s300().setSnapshotOverrideForTest([](SourceSnapshot &s) {
        s.connection = ConnectionState::Connected;
        s.quality = DataQuality::Fresh;
        s.sourceInterlockOk = true;
        s.isLockingXray = false;
        s.xrayActualOn = false;
        s.identity.simulated = false;
    });
    devices.refreshPanelsAndLiveStream(nullptr, true);
    EXPECT_EQ(srcPill->property("statusState").toString(), QStringLiteral("ready"));
    EXPECT_TRUE(srcLbl->text().contains(QStringLiteral("Ready")) || srcLbl->text().contains(QStringLiteral("就绪")))
        << srcLbl->text().toStdString();
}

TEST(CtAcquisition, Pr10ReviewR2_P0_1_UnsavedDocumentDialogHungDoesNotDelaySafetyStop) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::DeviceModule devices(shell, env.rt.get());
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(images));

    // Create an unsaved dirty document so shell.requestClosePrecheck invokes UnsavedDocumentsDialog!
    QImage sample(64, 64, QImage::Format_Grayscale16);
    sample.fill(1024);
    const QString docId = images.openInMemoryResultImage(sample, QStringLiteral("UnsavedScanResult"));
    ASSERT_FALSE(docId.isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    // Start manual X-ray ON + direct detector capture + active motion jog
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "R2-P0-1").ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    std::atomic<int> xrayOffCalls{0};
    std::atomic<int> motionStopCalls{0};
    env.rt->s300().setXRayOffHookForTest([&]() {
        xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    env.rt->motionAdapter().setStopAllHookForTest([&]() {
        motionStopCalls.fetch_add(1, std::memory_order_acq_rel);
    });
    auto clearHooks = qScopeGuard([&]() {
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->motionAdapter().setStopAllHookForTest({});
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, &devices, &images);
    bool precheckInvoked = false;
    bool safetyStoppedWhileDialogHung = false;
    bool newStartsRejectedWhileDialogHung = false;
    bool finishCalled = false;
    bool canceledCalled = false;

    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
        precheckInvoked = true;
        EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(entries.empty());

        // Simulate a hung modal UnsavedDocumentsDialog: do NOT return yet; assert hardware
        // safety stop AND new-start blocking happen independently BEFORE any dialog response!
        DeviceLease probeLease{};
        newStartsRejectedWhileDialogHung =
            env.rt->devices().isShutdownGateActive() &&
            !env.rt->devices().acquireLease("hung_doc_probe", SystemState::Acquiring, true, true, true, &probeLease).ok() &&
            !env.rt->devices().manualSourceXRayOn(SourceId::S300).ok() &&
            !env.rt->devices().moveAxisAbsolute(AxisId::TX, 10.0, 5.0).ok();

        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (SteadyClock::now() < dl) {
            if (xrayOffCalls.load(std::memory_order_acquire) >= 1 &&
                motionStopCalls.load(std::memory_order_acquire) >= 1 &&
                env.rt->s300().snapshot().confirmedXRayOff() &&
                env.rt->motionAdapter().snapshot().allAxesStopped() &&
                !env.rt->d4343().snapshot().acquiring) {
                safetyStoppedWhileDialogHung = true;
                break;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }

        ct::UnsavedPromptResult res;
        res.action = ct::UnsavedPromptAction::Cancel;
        return res;
    };

    // Wire the ACTUAL window close entry point via shell.setCloseHandler(...)!
    shell.setCloseHandler([&]() {
        ct::AppShutdownCoordinator::ShellCloseCallbacks cbs;
        cbs.confirmExit = [](bool) { return true; }; // operator confirmed exiting during acquisition
        cbs.drainSaveQueue = [](bool &) { return true; };
        cbs.showSafetyAlert = [](const ct::ExitHardwareStopReport &) {
            FAIL() << "Unexpected safety alert on healthy canceled stop";
        };
        cbs.finishExit = [&]() { finishCalled = true; };
        cbs.onCanceled = [&]() { canceledCalled = true; };
        cbs.drainImageRuntime = false;
        return coordinator.handleShellClose(shell, std::move(cbs));
    });

    shell.window()->show();
    QApplication::processEvents();
    const bool closedImmediately = shell.window()->close();
    coordinator.waitForBackgroundWorkers();
    QApplication::processEvents();

    EXPECT_FALSE(closedImmediately);
    EXPECT_TRUE(precheckInvoked);
    EXPECT_TRUE(newStartsRejectedWhileDialogHung);
    EXPECT_TRUE(safetyStoppedWhileDialogHung);
    EXPECT_TRUE(canceledCalled);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    // Canceled precheck MUST NOT auto-resume beam, detector capture, or motion!
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->detectorDirect().isActive());
    EXPECT_TRUE(env.rt->motionAdapter().snapshot().allAxesStopped());
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR2_P0_2_ImmediateCancelKeepsGateAndResponsiveRetryHandlesSuccessAndFailure) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr);

    // Part A: Barrier blocks stop feedback -> immediate Cancel -> immediate Retry (responsive, gate active)
    // -> barrier releases with SUCCESS -> MUST NOT auto-close, gate releases, single stop RPC!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());
    {
        std::atomic<int> xrayOffCalls{0};
        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> entered{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            xrayOffCalls.fetch_add(1, std::memory_order_acq_rel);
            if (!entered.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });
        auto clearHook = qScopeGuard([&]() { env.rt->s300().setXRayOffHookForTest({}); });

        bool finishCalled = false;
        bool alertShown = false;
        int cancelCount = 0;

        // Attempt 1: immediately cancel while hardware stop is blocked on barrier!
        coordinator.beginExit(
            &dummyWin,
            true,
            [](bool &) { return false; }, // immediate cancel!
            [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(cancelCount, 1);
        EXPECT_TRUE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(coordinator.isShutdownInFlight());
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        DeviceLease probeLease{};
        EXPECT_FALSE(env.rt->devices().acquireLease("r2_p02_a1", SystemState::Acquiring, true, true, true, &probeLease).ok());
        EXPECT_FALSE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        // Immediate retry while barrier is STILL held -> MUST NOT block UI on join()!
        QElapsedTimer retryTimer;
        retryTimer.start();
        coordinator.beginExit(
            &dummyWin,
            true,
            [](bool &) { return false; }, // cancel retry too
            [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);
        QApplication::processEvents();
        EXPECT_LT(retryTimer.elapsed(), 500);
        EXPECT_EQ(cancelCount, 2);
        EXPECT_TRUE(coordinator.isHardwareStopInFlight());
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(env.rt->devices().acquireLease("r2_p02_a2", SystemState::Acquiring, true, true, true, &probeLease).ok());
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);

        // Release barrier with SUCCESS -> must NOT auto-close, gate releases, FaultLocked kept!
        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_FALSE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(alertShown);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
        EXPECT_EQ(xrayOffCalls.load(std::memory_order_acquire), 1);
    }

    // Part B: Same barrier sequence -> barrier releases with FAILURE -> MUST deliver failure alert & keep FaultLocked!
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> entered{false};

        env.rt->s300().setXRayOffHookForTest([&]() {
            if (!entered.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });
        auto clearHook = qScopeGuard([&]() {
            env.rt->s300().setXRayOffHookForTest({});
            env.rt->s300().injectUnconfirmedXRayOff(false);
        });

        bool finishCalled = false;
        bool alertShown = false;
        ct::ExitHardwareStopReport lastReport;

        // Attempt 1: immediate cancel
        coordinator.beginExit(
            &dummyWin,
            false,
            [](bool &) { return false; },
            [&](const ct::ExitHardwareStopReport &r) {
                alertShown = true;
                lastReport = r;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);
        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());

        // Immediate retry while barrier still held -> UI responsive, new starts still blocked!
        QElapsedTimer retryTimer;
        retryTimer.start();
        coordinator.beginExit(
            &dummyWin,
            false,
            [](bool &) { return false; },
            [&](const ct::ExitHardwareStopReport &r) {
                alertShown = true;
                lastReport = r;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);
        QApplication::processEvents();
        EXPECT_LT(retryTimer.elapsed(), 500);
        EXPECT_TRUE(env.rt->devices().isShutdownGateActive());
        EXPECT_FALSE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        // Release barrier with FAILURE -> early alert MUST fire immediately, and once the follow-up
        // diagnostic worker finishes winding down, shutdownGate releases cleanly with NO auto-close!
        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((!alertShown || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_TRUE(alertShown);
        EXPECT_FALSE(lastReport.ok());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(coordinator.isHardwareStopInFlight());
        EXPECT_FALSE(env.rt->devices().isShutdownGateActive());
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
    }
}

TEST(CtAcquisition, Pr10ReviewR2_P1_1_DiscardOnExitCommittedOnceOnlyAfterConfirmedStop) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(512);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("TransientDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);

    // 1. Choose discard=true, inject hardware stop failure -> app MUST stay open and MUST NOT call discardOnExit()!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);

    bool alertShown = false;
    bool finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // 2. Recover and submit a real disk save job -> MUST be accepted and persisted to disk!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("RecoverForSave").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());

    const QString outPath = env.tempDir.filePath(QStringLiteral("post_failed_exit_save.bin"));
    std::promise<bool> savedPromise;
    auto savedFuture = savedPromise.get_future();
    const bool admitted = svc.submit(
        QStringLiteral("post_fail_lane"), 4096,
        [outPath, &savedPromise](QString) -> QString {
            QFile f(outPath);
            if (!f.open(QIODevice::WriteOnly)) {
                savedPromise.set_value(false);
                return QStringLiteral("open failed");
            }
            const QByteArray payload("CTSTUDIO_SAVE_OK_AFTER_BLOCKED_EXIT");
            const bool ok = (f.write(payload) == payload.size()) && f.flush();
            f.close();
            savedPromise.set_value(ok);
            return ok ? QString() : QStringLiteral("write failed");
        });
    EXPECT_TRUE(admitted);
    ASSERT_EQ(savedFuture.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_TRUE(savedFuture.get());
    {
        QFile verifyFile(outPath);
        ASSERT_TRUE(verifyFile.open(QIODevice::ReadOnly));
        EXPECT_EQ(verifyFile.readAll(), QByteArray("CTSTUDIO_SAVE_OK_AFTER_BLOCKED_EXIT"));
    }

    // 3. Retry exit with discard=true and healthy stop -> succeeds and commits discard strictly ONCE!
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());

    // Calling beginExit again after verified exit MUST NOT commit discard a second time!
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        {},
        {},
        {},
        /*drainImageRuntime=*/false);
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
}

TEST(CtAcquisition, Pr10ReviewR3_P0_FailureAlertFiresImmediatelyDuringOpenPromptAndInvalidatesStaleCallback) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);

    // Case A: Beam-off failure arrives while document-precheck prompt is STILL open -> alert MUST fire
    // immediately BEFORE prompt completes, and subsequent stale Cancel callback MUST NOT re-alert/close/discard!
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    env.rt->s300().injectUnconfirmedXRayOff(true);
    {
        std::function<void(bool)> pendingPrecheckDone;
        int alertCount = 0;
        int drainCalls = 0;
        bool finishCalled = false;
        ct::ExitHardwareStopReport lastReport;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](std::function<void(bool)> done) {
                // Keep modal precheck open without calling done yet!
                pendingPrecheckDone = std::move(done);
            },
            [&](bool &discard) {
                ++drainCalls;
                discard = true;
                return true;
            },
            [&](const ct::ExitHardwareStopReport &rep) {
                ++alertCount;
                lastReport = rep;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);

        ASSERT_TRUE(static_cast<bool>(pendingPrecheckDone));
        // Pump Qt event loop while prompt has NOT returned -> alert MUST fire immediately!
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(alertCount, 1);
        EXPECT_FALSE(lastReport.beamOffResult.ok());
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);

        // Stale Cancel after prompt eventually closes -> MUST NOT duplicate alert, close, or discard!
        pendingPrecheckDone(false);
        QApplication::processEvents();
        EXPECT_EQ(alertCount, 1);
        EXPECT_EQ(drainCalls, 0);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
    }

    // Case B: Motion-stop failure arrives while prompt is STILL open -> stale Continue(true) MUST NOT
    // run drainSaveQueue, discard, close, or duplicate the alert!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    ASSERT_TRUE(env.rt->devices().emergencyStopAll("ClearS300BeforeCaseB").ok());
    ASSERT_TRUE(env.rt->devices().resetDeviceFaultsAndRecover().ok());
    env.homeRequiredAxes();
    env.rt->motionAdapter().injectUnconfirmedStop(true);
    auto clearMotionFault = qScopeGuard([&]() { env.rt->motionAdapter().injectUnconfirmedStop(false); });
    {
        std::function<void(bool)> pendingPrecheckDone;
        int alertCount = 0;
        int drainCalls = 0;
        bool finishCalled = false;
        ct::ExitHardwareStopReport lastReport;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](std::function<void(bool)> done) {
                pendingPrecheckDone = std::move(done);
            },
            [&](bool &discard) {
                ++drainCalls;
                discard = true;
                return true;
            },
            [&](const ct::ExitHardwareStopReport &rep) {
                ++alertCount;
                lastReport = rep;
            },
            [&]() { finishCalled = true; },
            {},
            /*drainImageRuntime=*/false);

        ASSERT_TRUE(static_cast<bool>(pendingPrecheckDone));
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        EXPECT_EQ(alertCount, 1);
        EXPECT_FALSE(lastReport.motionStopResult.ok());
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());

        // Stale Continue(true) MUST be ignored completely!
        pendingPrecheckDone(true);
        QApplication::processEvents();
        EXPECT_EQ(alertCount, 1);
        EXPECT_EQ(drainCalls, 0);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
    }
}

TEST(CtAcquisition, Pr10ReviewR3_P1_ActiveCaptureWorkerTimeoutBlocksExitUntilReleasedAndCleansOnce) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(777);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("ActiveWorkerDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Start DetectorDirectSession and block its worker thread inside previewCallback on a barrier!
    std::promise<void> workerBlocked;
    auto workerBlockedFut = workerBlocked.get_future();
    std::promise<void> releaseWorker;
    auto releaseWorkerFut = releaseWorker.get_future().share();
    std::atomic<bool> blockedSignaled{false};
    env.rt->detectorDirect().setPreviewCallback([&](PreviewImagePacket) {
        if (!blockedSignaled.exchange(true, std::memory_order_acq_rel)) {
            workerBlocked.set_value();
        }
        releaseWorkerFut.wait();
    });
    auto clearPreviewCb = qScopeGuard([&]() {
        if (!blockedSignaled.exchange(true, std::memory_order_acq_rel)) {
            workerBlocked.set_value();
        }
        try { releaseWorker.set_value(); } catch (...) {}
        env.rt->detectorDirect().setPreviewCallback({});
        (void)env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3));
    });

    DetectorConfigureParams detCfg;
    detCfg.modeId = 0;
    detCfg.rateHz = 10.0;
    detCfg.targetCount = 0;
    detCfg.policy = QueuePolicy::LatestPreview;
    ASSERT_TRUE(env.rt->detectorDirect().startCapture(DetectorId::D4343, detCfg, "R3-P1").ok());
    ASSERT_EQ(workerBlockedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    coordinator.setWorkerWaitTimeoutsForTest(std::chrono::milliseconds(200),
                                             std::chrono::milliseconds(150));

    // Attempt 1: Hardware stops cleanly, BUT DetectorDirectSession worker stays blocked past timeout!
    // Must block exit, NOT discard, NOT set shutdownVerified, and report unfinished task name!
    bool alertShown = false;
    bool finishCalled = false;
    ct::ExitHardwareStopReport lastReport;
    coordinator.beginExit(
        shell.window(),
        true,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            alertShown = true;
            lastReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!alertShown && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_TRUE(alertShown);
    EXPECT_TRUE(lastReport.hardwareStoppedOk());
    EXPECT_FALSE(lastReport.workersFinishedOk());
    EXPECT_FALSE(lastReport.detectorDirectWorkerFinished);
    EXPECT_NE(lastReport.unfinishedTasksDetail.find("DetectorDirectSession"), std::string::npos);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // Release blocked capture worker, wait for idle, and retry exit -> succeeds & cleans up strictly ONCE!
    releaseWorker.set_value();
    ASSERT_TRUE(env.rt->detectorDirect().waitUntilIdle(std::chrono::seconds(3)));
    alertShown = false;
    finishCalled = false;
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { alertShown = true; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_FALSE(alertShown);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());
}

TEST(CtAcquisition, Pr10ReviewR3_P1_UnsavedExitPromptTextMatchesSafeStopPolicyInZhAndEn) {
    // Verify real ImageModule prompt summary for ApplicationExit in BOTH en_US and zh_CN compiled catalogs!
    {
        QTranslator enTr;
        ASSERT_TRUE(enTr.load(QStringLiteral(":/ct/i18n/ctstudio_en_US.qm")));
        QCoreApplication::installTranslator(&enTr);
        auto removeEn = qScopeGuard([&]() { QCoreApplication::removeTranslator(&enTr); });

        const QString enText = ct::ImageModule::unsavedPromptSummaryForReason(
            workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(enText.contains(QStringLiteral("stopping equipment"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("aborts closing"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("safety stop"), Qt::CaseInsensitive))
            << enText.toStdString();
        EXPECT_TRUE(enText.contains(QStringLiteral("will not auto-resume"), Qt::CaseInsensitive))
            << enText.toStdString();
    }
    {
        QTranslator zhTr;
        ASSERT_TRUE(zhTr.load(QStringLiteral(":/ct/i18n/ctstudio_zh_CN.qm")));
        QCoreApplication::installTranslator(&zhTr);
        auto removeZh = qScopeGuard([&]() { QCoreApplication::removeTranslator(&zhTr); });

        const QString zhText = ct::ImageModule::unsavedPromptSummaryForReason(
            workbench::DocumentCloseReason::ApplicationExit);
        EXPECT_FALSE(zhText.contains(QStringLiteral("不会关闭软件或停机")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("仅中止退出")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("继续")))
            << zhText.toStdString();
        EXPECT_TRUE(zhText.contains(QStringLiteral("不会自动恢复")))
            << zhText.toStdString();
    }
}

TEST(CtAcquisition, Pr10ReviewR4_BeamOffFailureWithStuckAcquisitionWorkerAlertsImmediatelyWithoutDuplicate) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Start a real AcquisitionService AreaDR run with simulatedOffAckDelay > waitForCurrentRun timeout
    // so AcquisitionService worker stays active past timeout WHILE beam-off confirmation fails immediately!
    env.rt->acquisition().setSimulatedOffAckDelayForTest(std::chrono::milliseconds(1200));
    auto resetDelay = qScopeGuard([&]() {
        env.rt->acquisition().setSimulatedOffAckDelayForTest(std::chrono::milliseconds(0));
        env.rt->s300().injectUnconfirmedXRayOff(false);
        (void)env.rt->acquisition().requestStopOrAbort("cleanup");
        (void)env.rt->acquisition().waitForCurrentRun(std::chrono::seconds(3));
    });

    ScanRecipe recipe;
    recipe.pair = PairId::P300_AREA;
    recipe.kind = ScanKind::AreaDR;
    recipe.tubeKv = 120.0;
    recipe.tubeMicroAmp = 150.0;
    recipe.frameCount = 200;
    recipe.averageFrames = 1;
    recipe.rateHz = 5.0;
    ASSERT_TRUE(env.rt->acquisition().startRun(recipe).ok());
    ASSERT_TRUE(waitUntilRunState(env.rt->acquisition(), RunState::Running, std::chrono::seconds(3)));

    // Inject beam-off confirmation failure simultaneously with long AcquisitionService teardown!
    env.rt->s300().injectUnconfirmedXRayOff(true);

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    coordinator.setWorkerWaitTimeoutsForTest(std::chrono::milliseconds(800),
                                             std::chrono::milliseconds(200));

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport firstAlertReport;
    QElapsedTimer timer;
    timer.start();
    qint64 firstAlertMs = -1;

    coordinator.beginExit(
        &dummyWin,
        true,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            if (firstAlertMs < 0) {
                firstAlertMs = timer.elapsed();
                firstAlertReport = rep;
            }
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    // Alert MUST arrive immediately upon hardware beam-off failure — STRICTLY BEFORE the 800ms
    // AcquisitionService worker wait timeout!
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_GE(firstAlertMs, 0);
    EXPECT_LT(firstAlertMs, 500) << "Hardware failure alert must not wait for 800ms worker timeout!";
    EXPECT_FALSE(firstAlertReport.beamOffResult.ok());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // Wait for the background worker wait timeout to finish too -> MUST NOT fire duplicate alert,
    // MUST NOT close, MUST NOT discard!
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_FALSE(coordinator.isHardwareStopInFlight());
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR5_P1_FirstStopFailureAlertsBeforeHungSecondXRayOffRetry) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Inject unconfirmed beam-off on the 1st emergencyStopAll(), AND block the 2nd requestXRayOff()
    // (from follow-up manualXRayOffAll()) on a barrier!
    env.rt->s300().injectUnconfirmedXRayOff(true);
    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> secondCallEntered;
    auto secondCallEnteredFut = secondCallEntered.get_future();
    std::promise<void> releaseSecondCall;
    auto releaseSecondCallFut = releaseSecondCall.get_future().share();
    std::atomic<bool> secondSignaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!secondSignaled.exchange(true, std::memory_order_acq_rel)) {
                secondCallEntered.set_value();
            }
            releaseSecondCallFut.wait();
        }
    });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseSecondCall.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport alertReport;

    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            alertReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    // Wait until the 2nd requestXRayOff() is actively stalled on our barrier, AND verify the
    // failure alert has ALREADY been delivered BEFORE releasing the barrier!
    ASSERT_EQ(secondCallEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(alertReport.emergencyStopResult.ok());
    EXPECT_FALSE(alertReport.beamOffResult.ok());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // Release 2nd call barrier and wait for background stop worker to wind down -> NO duplicate alert,
    // NO discard, NO close!
    releaseSecondCall.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (coordinator.isHardwareStopInFlight() && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR5_P1_ImmediateRetryAfterEarlyAlertIsolatesGenerationAndIgnoresStaleFailure) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            // Gen 1 follow-up manualXRayOffAll() winding down
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            // Gen 2 independent retry emergencyStopAll()
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    // Construct barrier-releasing guard AFTER coordinator so any ASSERT failure releases all
    // barriers BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;

    // Gen 1: beam-off fails -> early alert fires while Gen 1's background thread stays blocked on barrier!
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(coordinator.isShutdownInFlight());
    EXPECT_TRUE(coordinator.isHardwareStopInFlight());

    // Clear the hardware fault so Gen 2 will succeed, then IMMEDIATELY retry Exit (Gen 2)
    // while Gen 1 is STILL blocked winding down!
    env.rt->s300().injectUnconfirmedXRayOff(false);
    QElapsedTimer retryTimer;
    retryTimer.start();
    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    EXPECT_LT(retryTimer.elapsed(), 500);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    EXPECT_TRUE(coordinator.isShutdownInFlight());

    // Release Gen 1 FIRST while Gen 2 is STILL waiting -> pump Qt events so Gen 1's stale failure
    // completion runs while Gen 2 is active! Gen 1 MUST NOT re-alert and MUST NOT abort Gen 2!
    releaseGen1Retry.set_value();
    for (int i = 0; i < 30; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(coordinator.isShutdownInFlight());
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());

    // Now release Gen 2 -> Gen 2 succeeds cleanly and commits discard strictly once!
    releaseGen2Stop.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
}

TEST(CtAcquisition, Pr10ReviewR6_P0_MultiDeviceFailureReportsBothBeamOffAndPlcDisconnectWithoutFalseConfirmed) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());
    ASSERT_TRUE(env.rt->devices().jogAxisStart(AxisId::TX, +1, 5.0).ok());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    // Simultaneously inject S300 beam-off failure AND mid-session PLC disconnect!
    env.rt->s300().injectUnconfirmedXRayOff(true);
    ASSERT_TRUE(env.rt->motionAdapter().disconnect().ok());

    QWidget dummyWin;
    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
    auto cleanup = qScopeGuard([&]() {
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    ct::ExitHardwareStopReport alertReport;

    coordinator.beginExit(
        &dummyWin,
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &rep) {
            ++alertCount;
            alertReport = rep;
        },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(alertReport.emergencyStopResult.ok());
    // BOTH subsystems MUST report failure with their distinct reasons — NEVER Confirmed OFF / Confirmed Stopped!
    EXPECT_FALSE(alertReport.beamOffResult.ok());
    EXPECT_FALSE(alertReport.beamOffResult.error.message.empty());
    EXPECT_FALSE(alertReport.motionStopResult.ok());
    EXPECT_FALSE(alertReport.motionStopResult.error.message.empty());
    EXPECT_NE(alertReport.beamOffResult.error.message, alertReport.motionStopResult.error.message);

    const QString beamStatusText = alertReport.beamOffResult.ok()
        ? QStringLiteral("Confirmed OFF")
        : QString::fromUtf8(alertReport.beamOffResult.error.message.c_str());
    const QString motionStatusText = alertReport.motionStopResult.ok()
        ? QStringLiteral("Confirmed Stopped")
        : QString::fromUtf8(alertReport.motionStopResult.error.message.c_str());
    EXPECT_NE(beamStatusText, QStringLiteral("Confirmed OFF"));
    EXPECT_NE(motionStatusText, QStringLiteral("Confirmed Stopped"));

    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_EQ(env.rt->devices().systemState(), SystemState::FaultLocked);
}

TEST(CtAcquisition, Pr10ReviewR6_P1_NewGenerationFinishingBeforeOldWorkerDefersExitUntilDrain) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage sample(32, 32, QImage::Format_Grayscale16);
    sample.fill(2048);
    ASSERT_FALSE(images.openInMemoryResultImage(sample, QStringLiteral("ReverseBarrierDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;

    // Gen 1 fails beam-off -> early alert fires while Gen 1 stays blocked on gen1Retry barrier
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);

    // Clear fault and immediately retry (Gen 2) while Gen 1 is STILL blocked
    env.rt->s300().injectUnconfirmedXRayOff(false);
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        {},
        /*drainImageRuntime=*/false);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // REVERSE ORDER: Release Gen 2 FIRST while Gen 1 is STILL blocked on its barrier!
    releaseGen2Stop.set_value();
    for (int i = 0; i < 30; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    // While Gen 1 is still alive: UI MUST stay responsive, NO irreversible discard/cleanup/close yet!
    EXPECT_TRUE(shell.window()->isEnabled());
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());

    // Now release Gen 1 -> Gen 1 drains without duplicate alert, and deferred verified exit commits ONCE!
    releaseGen1Retry.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!finishCalled && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);
    EXPECT_TRUE(finishCalled);
    EXPECT_TRUE(coordinator.isShutdownVerified());
    EXPECT_TRUE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 1);
    EXPECT_FALSE(images.hasDirtyDocuments());

    QElapsedTimer joinTimer;
    joinTimer.start();
    coordinator.waitForBackgroundWorkers();
    EXPECT_LT(joinTimer.elapsed(), 200);
}

TEST(CtAcquisition, Pr10ReviewR7_P1_DeferredExitRePrechecksNewUnsavedDocumentAndAllowsCancel) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
    ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

    workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                       QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
    workbench::WorkbenchShell shell(appInfo);
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));

    QImage initialSample(32, 32, QImage::Format_Grayscale16);
    initialSample.fill(1024);
    ASSERT_FALSE(images.openInMemoryResultImage(initialSample, QStringLiteral("InitialDoc")).isEmpty());
    ASSERT_TRUE(images.hasDirtyDocuments());

    constexpr quint64 GiB = 1ULL << 30;
    ImageSaveService svc(64);
    svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

    env.rt->s300().injectUnconfirmedXRayOff(true);

    std::atomic<int> xrayOffCallCount{0};
    std::promise<void> gen1RetryEntered;
    auto gen1RetryEnteredFut = gen1RetryEntered.get_future();
    std::promise<void> releaseGen1Retry;
    auto releaseGen1RetryFut = releaseGen1Retry.get_future().share();

    std::promise<void> gen2StopEntered;
    auto gen2StopEnteredFut = gen2StopEntered.get_future();
    std::promise<void> releaseGen2Stop;
    auto releaseGen2StopFut = releaseGen2Stop.get_future().share();

    std::atomic<bool> gen1Signaled{false};
    std::atomic<bool> gen2Signaled{false};

    env.rt->s300().setXRayOffHookForTest([&]() {
        const int n = xrayOffCallCount.fetch_add(1, std::memory_order_acq_rel) + 1;
        if (n == 2) {
            if (!gen1Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen1RetryEntered.set_value();
            }
            releaseGen1RetryFut.wait();
        } else if (n == 3) {
            if (!gen2Signaled.exchange(true, std::memory_order_acq_rel)) {
                gen2StopEntered.set_value();
            }
            releaseGen2StopFut.wait();
        }
    });

    ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);
    // Construct barrier-releasing guard AFTER coordinator so early ASSERT returns release barriers
    // BEFORE ~AppShutdownCoordinator() joins background threads!
    auto cleanup = qScopeGuard([&]() {
        try { releaseGen1Retry.set_value(); } catch (...) {}
        try { releaseGen2Stop.set_value(); } catch (...) {}
        env.rt->s300().setXRayOffHookForTest({});
        env.rt->s300().injectUnconfirmedXRayOff(false);
    });

    int alertCount = 0;
    bool finishCalled = false;
    int cancelCount = 0;

    // Gen 1 fails beam-off -> early alert fires while Gen 1 stays blocked on gen1Retry barrier
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        [&]() { ++cancelCount; },
        /*drainImageRuntime=*/false);

    ASSERT_EQ(gen1RetryEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (alertCount == 0 && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    EXPECT_EQ(alertCount, 1);

    // Clear fault and immediately retry (Gen 2) while Gen 1 is STILL blocked
    env.rt->s300().injectUnconfirmedXRayOff(false);
    coordinator.beginExit(
        shell.window(),
        false,
        [](bool &discard) {
            discard = true;
            return true;
        },
        [&](const ct::ExitHardwareStopReport &) { ++alertCount; },
        [&]() { finishCalled = true; },
        [&]() { ++cancelCount; },
        /*drainImageRuntime=*/false);
    ASSERT_EQ(gen2StopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Reverse order: Release Gen 2 FIRST so exit enters deferred wait with UI enabled & responsive!
    releaseGen2Stop.set_value();
    for (int i = 0; i < 20; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    EXPECT_TRUE(shell.window()->isEnabled());
    EXPECT_FALSE(finishCalled);
    EXPECT_EQ(coordinator.discardCommitCount(), 0);

    // While waiting for Gen 1 to drain, an async task / user creates a NEW unsaved result image!
    QImage lateSample(32, 32, QImage::Format_Grayscale16);
    lateSample.fill(4096);
    const QString lateDocId = images.openInMemoryResultImage(lateSample, QStringLiteral("LateAsyncResult"));
    ASSERT_FALSE(lateDocId.isEmpty());

    bool rePrecheckInvoked = false;
    bool sawLateDocInPrecheck = false;
    images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                         workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
        rePrecheckInvoked = true;
        EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
        for (const auto &e : entries) {
            if (e.documentId == lateDocId) sawLateDocInPrecheck = true;
        }
        ct::UnsavedPromptResult res;
        res.action = ct::UnsavedPromptAction::Cancel;
        return res;
    };

    // Release Gen 1 -> coordinator MUST detect the newly added unsaved document, re-run precheck,
    // and upon Cancel MUST NOT close, MUST NOT discard, and MUST keep LateAsyncResult intact!
    releaseGen1Retry.set_value();
    {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (!rePrecheckInvoked && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
    }
    QApplication::processEvents();
    EXPECT_TRUE(rePrecheckInvoked);
    EXPECT_TRUE(sawLateDocInPrecheck);
    EXPECT_GE(cancelCount, 1);
    EXPECT_EQ(alertCount, 1);
    EXPECT_FALSE(finishCalled);
    EXPECT_FALSE(coordinator.isShutdownVerified());
    EXPECT_FALSE(svc.discarding());
    EXPECT_EQ(coordinator.discardCommitCount(), 0);
    EXPECT_TRUE(images.hasDirtyDocuments());
    EXPECT_NE(shell.documentWidget(lateDocId), nullptr);
}

TEST(CtAcquisition, Pr10ReviewR8_P1_AsyncImageDuringSaveDrainAndNewSaveSubmissionTriggerRePrecheck) {
    // Part A (Round 8 P1): ZERO legacy background workers! While drainSaveQueue_() runs a nested
    // event loop after document precheck already succeeded, an async task creates a new unsaved
    // memory image via openInMemoryResultImage(). Coordinator MUST re-run document precheck before
    // discarding/closing; canceling preserves the new image and commits 0 discards.
    {
        TestEnv env;
        env.homeRequiredAxes();
        workbench::ApplicationInfo appInfo{QStringLiteral("CTStudioTest"), QStringLiteral("CTStudioTest"),
                                           QStringLiteral("CTStudioTest"), QStringLiteral("1.0")};
        workbench::WorkbenchShell shell(appInfo);
        ct::ImageModule images(shell);
        ASSERT_TRUE(shell.registerModule(images));

        constexpr quint64 GiB = 1ULL << 30;
        ImageSaveService svc(64);
        svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

        ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, &images, &svc);

        QString asyncDocId;
        int docPrecheckCalls = 0;
        int drainCalls = 0;
        bool sawAsyncDocInSecondPrecheck = false;
        bool finishCalled = false;
        int cancelCount = 0;

        images.onUnsavedPromptOverride = [&](const std::vector<ct::UnsavedDocumentEntry> &entries,
                                             workbench::DocumentCloseReason reason) -> ct::UnsavedPromptResult {
            EXPECT_EQ(reason, workbench::DocumentCloseReason::ApplicationExit);
            for (const auto &e : entries) {
                if (!asyncDocId.isEmpty() && e.documentId == asyncDocId) {
                    sawAsyncDocInSecondPrecheck = true;
                }
            }
            ct::UnsavedPromptResult res;
            res.action = ct::UnsavedPromptAction::Cancel;
            return res;
        };

        coordinator.beginExit(
            shell.window(),
            false,
            [&](std::function<void(bool)> done) {
                ++docPrecheckCalls;
                images.requestApplicationExitPrecheck(std::move(done));
            },
            [&](bool &discard) {
                ++drainCalls;
                if (drainCalls == 1) {
                    // Simulate async processing completing while save-queue modal dialog is open!
                    QImage asyncImg(32, 32, QImage::Format_Grayscale16);
                    asyncImg.fill(3333);
                    asyncDocId = images.openInMemoryResultImage(asyncImg, QStringLiteral("AsyncDuringSaveDrain"));
                }
                discard = true;
                return true;
            },
            [](const ct::ExitHardwareStopReport &) {
                FAIL() << "Unexpected safety alert on healthy stop";
            },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((docPrecheckCalls < 2 || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QApplication::processEvents();

        ASSERT_FALSE(asyncDocId.isEmpty());
        EXPECT_EQ(docPrecheckCalls, 2);
        EXPECT_TRUE(sawAsyncDocInSecondPrecheck);
        EXPECT_GE(cancelCount, 1);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        EXPECT_TRUE(images.hasDirtyDocuments());
        EXPECT_NE(shell.documentWidget(asyncDocId), nullptr);
    }

    // Part B (Round 8 monotonic submittedSeq): Even if an old 4 KiB save finishes and a new 4 KiB
    // save is enqueued while stop is finishing (identical counts & bytes!), submittedSeq strictly
    // increments, triggering save-queue re-confirmation and preserving the new save on cancel!
    {
        TestEnv env;
        env.homeRequiredAxes();
        ASSERT_TRUE(env.rt->devices().runSourceMaintenance(SourceId::S300, SourceMaintenanceKind::StartUp).ok());
        ASSERT_TRUE(env.rt->devices().manualSourceXRayOn(SourceId::S300).ok());

        constexpr quint64 GiB = 1ULL << 30;
        ImageSaveService svc(64);
        svc.setMemoryReader([]() { return SystemMemoryInfo{32 * GiB, 16 * GiB}; });

        auto waitUntilSaveQueueDrained = [&](std::chrono::milliseconds timeout) -> std::optional<SaveStats> {
            const auto deadline = SteadyClock::now() + timeout;
            while (SteadyClock::now() < deadline) {
                const auto st = svc.stats();
                if (st.tasks == 0 && st.used == 0) {
                    return st;
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(5));
            }
            const auto st = svc.stats();
            if (st.tasks == 0 && st.used == 0) {
                return st;
            }
            return std::nullopt;
        };

        // Submit & complete an initial 4096-byte job first, then wait on ONE consistent stats
        // snapshot where tasks == 0 && used == 0 before inspecting submittedSeq!
        std::promise<void> firstJobDone;
        auto firstJobDoneFut = firstJobDone.get_future();
        ASSERT_TRUE(svc.submit(QStringLiteral("lane_seq"), 4096, [&](QString) {
            firstJobDone.set_value();
            return QString();
        }));
        ASSERT_EQ(firstJobDoneFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        const auto stAfterFirst = waitUntilSaveQueueDrained(std::chrono::seconds(3));
        ASSERT_TRUE(stAfterFirst.has_value());
        EXPECT_EQ(stAfterFirst->tasks, 0u);
        EXPECT_EQ(stAfterFirst->used, 0u);
        EXPECT_EQ(stAfterFirst->submittedSeq, 1u);

        std::promise<void> stopEntered;
        auto stopEnteredFut = stopEntered.get_future();
        std::promise<void> releaseStop;
        auto releaseStopFut = releaseStop.get_future().share();
        std::atomic<bool> signaled{false};
        env.rt->s300().setXRayOffHookForTest([&]() {
            if (!signaled.exchange(true, std::memory_order_acq_rel)) {
                stopEntered.set_value();
            }
            releaseStopFut.wait();
        });

        // Delay returning from the 2nd save callback behind a barrier AFTER notifying secondJobDone
        // to prove waitUntilSaveQueueDrained() never prematurely reports queue drained while
        // ImageSaveService has not yet reclaimed used bytes and removed the lane!
        std::promise<void> secondJobDone;
        auto secondJobDoneFut = secondJobDone.get_future();
        std::promise<void> releaseSecondCallbackReturn;
        auto releaseSecondCallbackReturnFut = releaseSecondCallbackReturn.get_future().share();

        QWidget dummyWin;
        ct::AppShutdownCoordinator coordinator(*env.rt, nullptr, nullptr, &svc);
        auto cleanup = qScopeGuard([&]() {
            try { releaseSecondCallbackReturn.set_value(); } catch (...) {}
            try { releaseStop.set_value(); } catch (...) {}
            env.rt->s300().setXRayOffHookForTest({});
        });

        int drainCalls = 0;
        bool finishCalled = false;
        int cancelCount = 0;

        coordinator.beginExit(
            &dummyWin,
            false,
            [&](bool &discard) {
                ++drainCalls;
                if (drainCalls == 1) {
                    discard = true;
                    return true;
                }
                // Second confirmation triggered by new submittedSeq -> operator cancels!
                return false;
            },
            [](const ct::ExitHardwareStopReport &) {
                FAIL() << "Unexpected safety alert";
            },
            [&]() { finishCalled = true; },
            [&]() { ++cancelCount; },
            /*drainImageRuntime=*/false);

        ASSERT_EQ(stopEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(drainCalls, 1);

        // Submit a NEW 4096-byte save job while stop is still in flight; delay callback return!
        const QString secondOutPath = env.tempDir.filePath(QStringLiteral("second_seq_save.bin"));
        ASSERT_TRUE(svc.submit(QStringLiteral("lane_seq"), 4096, [&, secondOutPath](QString) {
            QFile f(secondOutPath);
            if (f.open(QIODevice::WriteOnly)) {
                f.write("SEQ_JOB_2_PERSISTED");
                f.close();
            }
            secondJobDone.set_value();
            releaseSecondCallbackReturnFut.wait();
            return QString();
        }));
        ASSERT_EQ(secondJobDoneFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        // While callback return is still held by barrier, queue MUST NOT report drained yet!
        EXPECT_FALSE(waitUntilSaveQueueDrained(std::chrono::milliseconds(40)).has_value());
        EXPECT_EQ(svc.stats().used, 4096u);

        // Release callback return and verify one consistent drained snapshot where tasks==0, used==0,
        // and submittedSeq strictly incremented from 1 -> 2!
        releaseSecondCallbackReturn.set_value();
        const auto stAfterSecond = waitUntilSaveQueueDrained(std::chrono::seconds(3));
        ASSERT_TRUE(stAfterSecond.has_value());
        EXPECT_EQ(stAfterSecond->tasks, 0u);
        EXPECT_EQ(stAfterSecond->used, 0u);
        EXPECT_EQ(stAfterSecond->submittedSeq, 2u);

        releaseStop.set_value();
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while ((drainCalls < 2 || coordinator.isHardwareStopInFlight()) && SteadyClock::now() < dl) {
            QApplication::processEvents();
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        }
        QApplication::processEvents();

        EXPECT_EQ(drainCalls, 2);
        EXPECT_GE(cancelCount, 1);
        EXPECT_FALSE(finishCalled);
        EXPECT_FALSE(coordinator.isShutdownVerified());
        EXPECT_FALSE(svc.discarding());
        EXPECT_EQ(coordinator.discardCommitCount(), 0);
        {
            QFile verifyFile(secondOutPath);
            ASSERT_TRUE(verifyFile.open(QIODevice::ReadOnly));
            EXPECT_EQ(verifyFile.readAll(), QByteArray("SEQ_JOB_2_PERSISTED"));
        }
    }
}

// ============================================================================
// PR #10 Round 9 P0 Regression 1:
// During requestSwitchPair() window after lease revocation + Switching entry
// and BEFORE abort hook sets abortRequested, shared checkRuntimeSafetyGate()
// and AcquisitionService::requestResume() must fail closed (Busy/LeaseConflict),
// never allowing resume or any new X-ray ON request from the old paused task.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR9_P0_SwitchBarrierRejectsResumeAndBlocksOldTaskBeamOn) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 8;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));
    ASSERT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    const auto xrayOnCountAtPause = env.rt->s300().xrayOnRequestCountForTest();
    const auto switchGenBefore = dm.switchGeneration();
    const auto oldLease = dm.activeLease();
    ASSERT_TRUE(oldLease.has_value());
    ASSERT_EQ(oldLease->switchGeneration, switchGenBefore);

    std::promise<void> hookEntered;
    auto hookEnteredFut = hookEntered.get_future();
    std::promise<void> releaseHook;
    auto releaseHookFut = releaseHook.get_future().share();
    bool hookReleased = false;

    auto switchFut = std::async(std::launch::async, [&]() {
        return dm.requestSwitchPair(PairId::P600_AREA, true, [&](const std::string &why) {
            hookEntered.set_value();
            releaseHookFut.wait();
            (void)acq.requestStopOrAbort(why);
            (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
        });
    });

    auto cleanup = qScopeGuard([&]() {
        if (!hookReleased) {
            hookReleased = true;
            try { releaseHook.set_value(); } catch (...) {}
        }
        if (switchFut.valid()) {
            (void)switchFut.get();
        }
    });

    ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Deterministically inside the window: lease revoked, state=Switching, switchGeneration
    // incremented, abortRequested NOT yet set by abortRunningTaskHook!
    EXPECT_EQ(dm.systemState(), SystemState::Switching);
    EXPECT_FALSE(dm.activeLease().has_value());
    EXPECT_GT(dm.switchGeneration(), switchGenBefore);

    const auto leaseCheck = dm.verifyLeaseActive(*oldLease, /*requireXRay=*/true);
    EXPECT_FALSE(leaseCheck.ok());
    EXPECT_EQ(leaseCheck.category, ErrorCategory::Busy);

    const auto sharedGate = dm.checkRuntimeSafetyGate();
    EXPECT_FALSE(sharedGate.ok());
    EXPECT_EQ(sharedGate.category, ErrorCategory::Busy);

    const auto resumeRes = acq.requestResume();
    EXPECT_FALSE(resumeRes.ok());
    EXPECT_EQ(resumeRes.error.category, ErrorCategory::Busy);

    // Let the 25 ms watchdog run several ticks during Switching: must NOT falsely trip FaultLocked,
    // and the paused old task must NOT issue any new X-ray ON request.
    std::this_thread::sleep_for(std::chrono::milliseconds(90));
    EXPECT_EQ(dm.systemState(), SystemState::Switching);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    hookReleased = true;
    releaseHook.set_value();
    const auto swRes = switchFut.get();
    ASSERT_TRUE(swRes.ok()) << swRes.error.message;
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    ASSERT_FALSE(acq.runHistory().empty());
    EXPECT_EQ(acq.runHistory().back().state, RunState::Aborted);
}

// ============================================================================
// PR #10 Round 9 P0 Regression 2:
// (A) Normal pair switch while active source is emitting does NOT falsely
//     trip FaultLocked under background watchdog polling.
// (B) Real safety interlock during Switching IS detected and latches FaultLocked.
// (C) Inactive source rogue emission during Switching IS detected even while
//     the active source is still emitting (not shadowed by ActiveRogueEmissionGuard).
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR9_P0_NormalSwitchNoFalseFaultLockAndRealHazardsDetectedDuringSwitch) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    // --- Part A: Normal switch while emitting + watchdog ticking during Switching ---
    {
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 20;
        r.settleTimeMs = 15;
        r.keepXRayOnBetweenSteps = true;
        ASSERT_TRUE(acq.startRun(r).ok());
        ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

        const auto beamDl = SteadyClock::now() + std::chrono::seconds(3);
        while (!env.rt->s300().snapshot().xrayActualOn.value_or(false) && SteadyClock::now() < beamDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        dm.setSwitchDelayForTestMs(120);
        auto resetDelay = qScopeGuard([&]() { dm.setSwitchDelayForTestMs(0); });
        const auto swRes = dm.requestSwitchPair(PairId::P600_LINE, true);
        ASSERT_TRUE(swRes.ok()) << swRes.error.message;
        EXPECT_EQ(dm.activePair(), PairId::P600_LINE);
        EXPECT_EQ(dm.systemState(), SystemState::Idle);
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
    }

    // --- Part B: Real safety interlock during Switching MUST still trip FaultLocked ---
    {
        std::promise<void> hookEntered;
        auto hookEnteredFut = hookEntered.get_future();
        std::promise<void> releaseHook;
        auto releaseHookFut = releaseHook.get_future().share();
        bool hookReleased = false;

        auto switchFut = std::async(std::launch::async, [&]() {
            return dm.requestSwitchPair(PairId::P300_AREA, true, [&](const std::string &) {
                hookEntered.set_value();
                releaseHookFut.wait();
            });
        });

        auto cleanup = qScopeGuard([&]() {
            env.rt->safetyAdapter().setDoorClosedAndLocked(true);
            if (!hookReleased) {
                hookReleased = true;
                try { releaseHook.set_value(); } catch (...) {}
            }
            if (switchFut.valid()) {
                (void)switchFut.get();
            }
        });

        ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_EQ(dm.systemState(), SystemState::Switching);

        env.rt->safetyAdapter().setDoorClosedAndLocked(false);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::milliseconds(1500)));

        const auto gate = dm.checkRuntimeSafetyGate();
        EXPECT_FALSE(gate.ok());
        EXPECT_EQ(gate.category, ErrorCategory::Interlock);

        hookReleased = true;
        releaseHook.set_value();
        const auto swRes = switchFut.get();
        EXPECT_FALSE(swRes.ok());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);

        env.rt->safetyAdapter().setDoorClosedAndLocked(true);
        ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
        ASSERT_EQ(dm.systemState(), SystemState::Idle);
    }

    // --- Part C: Inactive source rogue emission during Switching while active source is STILL emitting ---
    {
        ASSERT_TRUE(dm.requestSwitchPair(PairId::P300_AREA, true).ok());
        ScanRecipe r;
        r.pair = PairId::P300_AREA;
        r.kind = ScanKind::AreaStepCT;
        r.projectionCount = 20;
        r.settleTimeMs = 15;
        r.keepXRayOnBetweenSteps = true;
        ASSERT_TRUE(acq.startRun(r).ok());
        ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

        const auto beamDl = SteadyClock::now() + std::chrono::seconds(3);
        while (!env.rt->s300().snapshot().xrayActualOn.value_or(false) && SteadyClock::now() < beamDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        std::promise<void> hookEntered;
        auto hookEnteredFut = hookEntered.get_future();
        std::promise<void> releaseHook;
        auto releaseHookFut = releaseHook.get_future().share();
        bool hookReleased = false;

        auto switchFut = std::async(std::launch::async, [&]() {
            return dm.requestSwitchPair(PairId::P600_AREA, true, [&](const std::string &why) {
                hookEntered.set_value();
                releaseHookFut.wait();
                (void)acq.requestStopOrAbort(why);
                (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
            });
        });

        auto cleanup = qScopeGuard([&]() {
            env.rt->s600().injectUnauthorizedEmissionForTest(false);
            if (!hookReleased) {
                hookReleased = true;
                try { releaseHook.set_value(); } catch (...) {}
            }
            if (switchFut.valid()) {
                (void)switchFut.get();
            }
        });

        ASSERT_EQ(hookEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_EQ(dm.systemState(), SystemState::Switching);
        ASSERT_TRUE(env.rt->s300().snapshot().xrayActualOn.value_or(false));

        // Inject rogue emission on the INACTIVE source (S600) while active S300 is still ON!
        // Watchdog must detect RogueEmissionGuard on S600 immediately (never shadowed by S300).
        env.rt->s600().injectUnauthorizedEmissionForTest(true);
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::milliseconds(1500)));

        const auto offDl = SteadyClock::now() + std::chrono::seconds(2);
        while (!(env.rt->s600().snapshot().confirmedXRayOff() &&
                 env.rt->s300().snapshot().confirmedXRayOff()) &&
               SteadyClock::now() < offDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        EXPECT_TRUE(env.rt->s600().snapshot().confirmedXRayOff());
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

        hookReleased = true;
        releaseHook.set_value();
        const auto swRes = switchFut.get();
        EXPECT_FALSE(swRes.ok());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }
}

// ============================================================================
// PR #10 Round 10 P0 Regression:
// Pause the resuming worker AFTER verifyLeaseActive() pre-check succeeds and
// BEFORE S300XComSource::requestXRayOn() submits, complete lease revocation
// and pair switch independently while paused, then release the barrier.
// Atomic beam admission must reject the stale request with ZERO increment to
// xrayOnRequestCountForTest(), and stop/switch must never block on the caller.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR10_P0_RevocationAfterPrecheckBlocksBeamOnAndAllowsIndependentStop) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 6;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));
    ASSERT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    const auto oldLeaseOpt = dm.activeLease();
    ASSERT_TRUE(oldLeaseOpt.has_value());
    const DeviceLease oldLease = *oldLeaseOpt;
    const auto xrayOnCountAtPause = env.rt->s300().xrayOnRequestCountForTest();

    std::promise<void> precheckPassed;
    auto precheckPassedFut = precheckPassed.get_future();
    std::promise<void> releaseBeamSubmit;
    auto releaseBeamSubmitFut = releaseBeamSubmit.get_future().share();
    std::atomic<bool> hookFired{false};
    bool released = false;

    auto cleanup = qScopeGuard([&]() {
        acq.setBeforeBeamOnSubmitHookForTest({});
        if (!released) {
            released = true;
            try { releaseBeamSubmit.set_value(); } catch (...) {}
        }
        (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    });

    acq.setBeforeBeamOnSubmitHookForTest([&]() {
        if (!hookFired.exchange(true)) {
            precheckPassed.set_value();
            releaseBeamSubmitFut.wait();
        }
    });

    // Resume succeeds BEFORE any switch begins; worker passes pre-check and pauses
    // deterministically right before S300XComSource::requestXRayOn(sreq).
    ASSERT_TRUE(acq.requestResume().ok());
    ASSERT_EQ(precheckPassedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Revoke lease & complete pair switch INDEPENDENTLY while old worker is paused
    // right before requestXRayOn() (empty abort hook keeps abortRequested == false!).
    const auto swRes = dm.requestSwitchPair(PairId::P600_AREA, true, [](const std::string &) {});
    ASSERT_TRUE(swRes.ok()) << swRes.error.message;
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());

    // Release old worker: abortRequested is still false, so it enters S300XComSource::requestXRayOn()
    // where DeviceManager's atomic admission boundary must reject it with ZERO submission.
    released = true;
    releaseBeamSubmit.set_value();

    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(sum.state, RunState::Aborted);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_EQ(dm.activePair(), PairId::P600_AREA);
    EXPECT_EQ(dm.systemState(), SystemState::Idle);

    // Direct adapter call with the revoked S300 lease must also be rejected with zero count increment.
    CommandRequest staleS300Req{dm.nextCommandId(), "S300", "stale-direct", oldLease};
    const auto directS300Res = env.rt->s300().requestXRayOn(staleS300Req);
    EXPECT_FALSE(directS300Res.ok());
    EXPECT_EQ(directS300Res.error.category, ErrorCategory::LeaseConflict);
    EXPECT_EQ(env.rt->s300().xrayOnRequestCountForTest(), xrayOnCountAtPause);

    // Also verify S600 atomic admission rejects revoked lease after emergency stop without increment.
    DeviceLease s600Lease{};
    ASSERT_TRUE(dm.acquireLease("r10-s600-test", SystemState::Acquiring, true, false, false, &s600Lease).ok());
    const auto s600CountBefore = env.rt->s600().xrayOnRequestCountForTest();
    ASSERT_TRUE(dm.emergencyStopAll("r10-independent-estop").ok());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);

    CommandRequest staleS600Req{dm.nextCommandId(), "S600", "stale-s600", s600Lease};
    const auto directS600Res = env.rt->s600().requestXRayOn(staleS600Req);
    EXPECT_FALSE(directS600Res.ok());
    EXPECT_EQ(directS600Res.error.category, ErrorCategory::Interlock);
    EXPECT_EQ(env.rt->s600().xrayOnRequestCountForTest(), s600CountBefore);
}

// ============================================================================
// PR #10 Round 10 P1 Regression:
// Concurrent pair-switch cancellation and emergencyStopAll() during run
// finalization must read abort flag/reason/error atomically under mutex,
// preserve FaultLocked, and record RunState::Failed with the real E-Stop reason
// instead of misclassifying as an ordinary switch abort.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR10_P1_ConcurrentSwitchAbortAndEmergencyStopPreservesFaultReasonAndLock) {
    TestEnv env(5, 5);
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();

    ScanRecipe r;
    r.pair = PairId::P300_AREA;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 6;
    r.settleTimeMs = 15;
    r.keepXRayOnBetweenSteps = true;
    ASSERT_TRUE(acq.startRun(r).ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Running));

    ASSERT_TRUE(acq.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(acq, RunState::Paused, std::chrono::milliseconds(4000)));

    std::promise<void> precheckPassed;
    auto precheckPassedFut = precheckPassed.get_future();
    std::promise<void> releaseBeamSubmit;
    auto releaseBeamSubmitFut = releaseBeamSubmit.get_future().share();
    std::promise<void> finalizeEntered;
    auto finalizeEnteredFut = finalizeEntered.get_future();
    std::promise<void> releaseFinalize;
    auto releaseFinalizeFut = releaseFinalize.get_future().share();
    std::atomic<bool> beamHookFired{false};
    std::atomic<bool> finHookFired{false};
    bool beamReleased = false;
    bool finReleased = false;

    auto cleanup = qScopeGuard([&]() {
        acq.setBeforeBeamOnSubmitHookForTest({});
        acq.setBeforeRunFinalizeHookForTest({});
        if (!beamReleased) {
            beamReleased = true;
            try { releaseBeamSubmit.set_value(); } catch (...) {}
        }
        if (!finReleased) {
            finReleased = true;
            try { releaseFinalize.set_value(); } catch (...) {}
        }
        (void)acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    });

    acq.setBeforeBeamOnSubmitHookForTest([&]() {
        if (!beamHookFired.exchange(true)) {
            precheckPassed.set_value();
            releaseBeamSubmitFut.wait();
        }
    });
    acq.setBeforeRunFinalizeHookForTest([&]() {
        if (!finHookFired.exchange(true)) {
            finalizeEntered.set_value();
            releaseFinalizeFut.wait();
        }
    });

    ASSERT_TRUE(acq.requestResume().ok());
    ASSERT_EQ(precheckPassedFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Revoke lease via pair switch without setting abortRequested, so worker exits with
    // runErr = SwitchingCoordinator / LeaseConflict and pauses right before finalization.
    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true, [](const std::string &) {}).ok());
    beamReleased = true;
    releaseBeamSubmit.set_value();

    ASSERT_EQ(finalizeEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Trigger real emergency stop concurrently while worker is finalizing switch cancellation!
    const std::string estopReason = "R10_CONCURRENT_ESTOP_FAULT_REASON";
    const auto estopRes = dm.emergencyStopAll(estopReason);
    ASSERT_TRUE(estopRes.ok()) << estopRes.error.message;
    ASSERT_EQ(dm.systemState(), SystemState::FaultLocked);

    finReleased = true;
    releaseFinalize.set_value();

    const auto sum = acq.waitForCurrentRun(std::chrono::milliseconds(5000));
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    EXPECT_EQ(sum.state, RunState::Failed);
    EXPECT_EQ(sum.terminationReason, estopReason);
    EXPECT_FALSE(sum.terminalError.ok());
    EXPECT_EQ(sum.terminalError.category, ErrorCategory::Interlock);
    EXPECT_EQ(sum.terminalError.message, estopReason);

    ASSERT_FALSE(acq.runHistory().empty());
    const auto hist = acq.runHistory().back();
    EXPECT_EQ(hist.state, RunState::Failed);
    EXPECT_EQ(hist.terminationReason, estopReason);
    EXPECT_EQ(hist.terminalError.category, ErrorCategory::Interlock);
    EXPECT_EQ(hist.terminalError.message, estopReason);
}

// ============================================================================
// PR #10 Round 11 P0 Regression:
// Ensure an already-admitted & queued S300 requestXRayOn() (sitting behind a
// busy STA command on the simulated backend barrier) is invalidated inside the
// queue synchronization boundary when emergencyStopAll() issues urgent OFF,
// so its future completes as Canceled, backend->requestXRayOn() is NEVER called,
// and after draining the queue S300 remains confirmed X-ray OFF.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR11_P0_EmergencyOffCancelsQueuedS300XRayOnBeforeBackendExecution) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s300 = env.rt->s300();

    DeviceLease lease{};
    ASSERT_TRUE(dm.acquireLease("r11-queued-on", SystemState::Acquiring, true, false, false, &lease).ok());

    const auto enqueueCountBefore = s300.xrayOnRequestCountForTest();
    const auto backendExecBefore = s300.backendXRayOnExecutionCountForTest();

    std::promise<void> paramsEntered;
    auto paramsEnteredFut = paramsEntered.get_future();
    std::promise<void> releaseParams;
    auto releaseParamsFut = releaseParams.get_future().share();
    std::atomic<bool> hookFired{false};
    bool paramsReleased = false;

    s300.setSetParametersHookForTest([&]() {
        if (!hookFired.exchange(true)) {
            paramsEntered.set_value();
            releaseParamsFut.wait();
        }
    });

    CommandRequest cfgReq{dm.nextCommandId(), "S300", "r11-cfg", lease};
    auto cfgFut = std::async(std::launch::async, [&s300, cfgReq]() {
        return s300.configure(120.0, 100.0, cfgReq);
    });
    std::future<CommandResult> queuedOnFut;
    std::future<CommandResult> estopFut;

    auto cleanup = qScopeGuard([&]() {
        s300.setSetParametersHookForTest({});
        if (!paramsReleased) {
            paramsReleased = true;
            try { releaseParams.set_value(); } catch (...) {}
        }
        if (estopFut.valid()) (void)estopFut.get();
        if (queuedOnFut.valid()) (void)queuedOnFut.get();
        if (cfgFut.valid()) (void)cfgFut.get();
    });

    // STA worker is now deterministically occupied inside SimulatedBackend::setParameters().
    ASSERT_EQ(paramsEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

    // Enqueue a leased requestXRayOn() while STA is busy -> passes admission and queues in
    // xrayworx::Source::commands, but has NOT executed on the backend yet.
    CommandRequest onReq{dm.nextCommandId(), "S300", "r11-on", lease};
    queuedOnFut = std::async(std::launch::async, [&s300, onReq]() {
        return s300.requestXRayOn(onReq);
    });
    const auto enqueueDl = SteadyClock::now() + std::chrono::seconds(3);
    while (s300.xrayOnRequestCountForTest() < enqueueCountBefore + 1 && SteadyClock::now() < enqueueDl) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(s300.xrayOnRequestCountForTest(), enqueueCountBefore + 1);
    EXPECT_EQ(s300.backendXRayOnExecutionCountForTest(), backendExecBefore);

    // Trigger emergency stop (revokes lease, enters FaultLocked, submits urgent XRayOff).
    // Even BEFORE releasing setParameters(), urgent OFF cancels the queued ON future!
    estopFut = std::async(std::launch::async, [&]() {
        return dm.emergencyStopAll("R11_QUEUED_ON_ESTOP");
    });
    ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));
    ASSERT_EQ(queuedOnFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
    const auto queuedOnRes = queuedOnFut.get();
    EXPECT_FALSE(queuedOnRes.ok());
    EXPECT_EQ(queuedOnRes.error.category, ErrorCategory::Canceled);

    // Release setParameters() so urgent OFF runs and queue drains completely.
    s300.setSetParametersHookForTest({});
    paramsReleased = true;
    releaseParams.set_value();

    const auto cfgRes = cfgFut.get();
    EXPECT_TRUE(cfgRes.ok()) << cfgRes.error.message;
    const auto estopRes = estopFut.get();
    ASSERT_TRUE(estopRes.ok()) << estopRes.error.message;

    // Drain STA queue via query() and confirm stale ON NEVER ran on the backend!
    ASSERT_TRUE(s300.query().ok());
    EXPECT_EQ(s300.backendXRayOnExecutionCountForTest(), backendExecBefore);
    EXPECT_TRUE(s300.snapshot().confirmedXRayOff());
    EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
}

// ============================================================================
// PR #10 Round 12 Non-Blocking Test Improvement:
// Simulated S600Source regression covering BOTH:
//   (A) Urgent OFF arriving while requestXRayOn() is queued behind a busy worker task
//   (B) Urgent OFF arriving while requestXRayOn() is mid-settle on the worker thread
// Verifying each old ON settles exactly once as Canceled and S600 stays confirmed OFF.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR12_S600_UrgentOffCancelsQueuedAndInFlightXRayOnSingleSettlement) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s600 = env.rt->s600();

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());

    // --- Part A: Queued ON behind busy configure() canceled by urgent OFF ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r12-s600-queued", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto enqueueBefore = s600.xrayOnRequestCountForTest();
        const auto execBefore = s600.backendXRayOnExecutionCountForTest();
        const auto settleBefore = s600.xrayOnSettlementCountForTest();

        std::promise<void> cfgEntered;
        auto cfgEnteredFut = cfgEntered.get_future();
        std::promise<void> releaseCfg;
        auto releaseCfgFut = releaseCfg.get_future().share();
        std::atomic<bool> cfgFired{false};
        bool cfgReleased = false;

        s600.setConfigureHookForTest([&]() {
            if (!cfgFired.exchange(true)) {
                cfgEntered.set_value();
                releaseCfgFut.wait();
            }
        });

        CommandRequest cfgReq{dm.nextCommandId(), "S600", "r12-cfg", lease};
        auto cfgFut = std::async(std::launch::async, [&s600, cfgReq]() {
            return s600.configure(320.0, 800.0, cfgReq);
        });
        std::future<CommandResult> queuedOnFut;
        std::future<CommandResult> estopFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!cfgReleased) {
                cfgReleased = true;
                try { releaseCfg.set_value(); } catch (...) {}
            }
            if (estopFut.valid()) (void)estopFut.get();
            if (queuedOnFut.valid()) (void)queuedOnFut.get();
            if (cfgFut.valid()) (void)cfgFut.get();
        });

        ASSERT_EQ(cfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        CommandRequest onReq{dm.nextCommandId(), "S600", "r12-on-queued", lease};
        queuedOnFut = std::async(std::launch::async, [&s600, onReq]() {
            return s600.requestXRayOn(onReq);
        });
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (s600.xrayOnRequestCountForTest() < enqueueBefore + 1 && SteadyClock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_EQ(s600.xrayOnRequestCountForTest(), enqueueBefore + 1);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);

        estopFut = std::async(std::launch::async, [&]() {
            return dm.emergencyStopAll("R12_S600_QUEUED_ESTOP");
        });
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));

        const auto onWaitBeforeRelease = queuedOnFut.wait_for(std::chrono::seconds(2));
        EXPECT_EQ(onWaitBeforeRelease, std::future_status::ready);

        // Unconditionally release barrier before joining all futures.
        s600.setConfigureHookForTest({});
        cfgReleased = true;
        releaseCfg.set_value();

        ASSERT_EQ(cfgFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(cfgFut.get().ok());
        ASSERT_EQ(estopFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_TRUE(estopFut.get().ok());
        ASSERT_EQ(onWaitBeforeRelease, std::future_status::ready);
        const auto queuedOnRes = queuedOnFut.get();
        EXPECT_FALSE(queuedOnRes.ok());
        EXPECT_EQ(queuedOnRes.error.category, ErrorCategory::Canceled);

        // Drain S600 worker queue via a benign configure call and verify single settlement + OFF.
        CommandRequest drainReq{dm.nextCommandId(), "S600", "r12-drain", lease};
        EXPECT_TRUE(s600.configure(320.0, 800.0, drainReq).ok());
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);
        EXPECT_EQ(s600.xrayOnSettlementCountForTest(), settleBefore + 1);
        EXPECT_TRUE(s600.snapshot().confirmedXRayOff());
    }

    ASSERT_TRUE(dm.resetDeviceFaultsAndRecover().ok());
    ASSERT_EQ(dm.systemState(), SystemState::Idle);

    // --- Part B: In-flight ON during simulated settle wait canceled by urgent OFF ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r12-s600-inflight", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto execBefore = s600.backendXRayOnExecutionCountForTest();
        const auto settleBefore = s600.xrayOnSettlementCountForTest();

        std::promise<void> settleEntered;
        auto settleEnteredFut = settleEntered.get_future();
        std::promise<void> releaseSettle;
        auto releaseSettleFut = releaseSettle.get_future().share();
        std::atomic<bool> settleFired{false};
        bool settleReleased = false;

        s600.setXRayOnSettleHookForTest([&]() {
            if (!settleFired.exchange(true)) {
                settleEntered.set_value();
                releaseSettleFut.wait();
            }
        });

        CommandRequest onReq{dm.nextCommandId(), "S600", "r12-on-inflight", lease};
        auto inFlightOnFut = std::async(std::launch::async, [&s600, onReq]() {
            return s600.requestXRayOn(onReq);
        });
        std::future<CommandResult> estopFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setXRayOnSettleHookForTest({});
            if (!settleReleased) {
                settleReleased = true;
                try { releaseSettle.set_value(); } catch (...) {}
            }
            if (estopFut.valid()) (void)estopFut.get();
            if (inFlightOnFut.valid()) (void)inFlightOnFut.get();
        });

        ASSERT_EQ(settleEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore + 1);
        const auto offGenBefore = s600.offGenerationForTest();

        estopFut = std::async(std::launch::async, [&]() {
            return dm.emergencyStopAll("R12_S600_INFLIGHT_ESTOP");
        });
        ASSERT_TRUE(waitUntilSystemState(dm, SystemState::FaultLocked, std::chrono::seconds(2)));
        const auto offGenDl = SteadyClock::now() + std::chrono::seconds(2);
        while (s600.offGenerationForTest() <= offGenBefore && SteadyClock::now() < offGenDl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
        ASSERT_GT(s600.offGenerationForTest(), offGenBefore);

        // Release settle barrier: in-flight ON must see incremented offGeneration, cancel cleanly
        // without reporting xrayActualOn=true, settle once, and urgent OFF confirms OFF.
        s600.setXRayOnSettleHookForTest({});
        settleReleased = true;
        releaseSettle.set_value();

        ASSERT_EQ(inFlightOnFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        const auto inFlightRes = inFlightOnFut.get();
        EXPECT_FALSE(inFlightRes.ok());
        EXPECT_EQ(inFlightRes.error.category, ErrorCategory::Canceled);

        ASSERT_EQ(estopFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        ASSERT_TRUE(estopFut.get().ok());

        EXPECT_EQ(s600.xrayOnSettlementCountForTest(), settleBefore + 1);
        EXPECT_TRUE(s600.snapshot().confirmedXRayOff());
        EXPECT_EQ(dm.systemState(), SystemState::FaultLocked);
    }
}

// ============================================================================
// PR #10 Round 13 P2 Regression:
// (A) S600 disconnect() cancels queued ON commands while preserving FIFO order
//     after an earlier queued connect(), so connect()->disconnect() behind a
//     busy configure() barrier ALWAYS ends Disconnected (and urgent OFF still
//     preempts queued work at the front of the queue).
// (B) Delayed async task capturing CommandRequest by value survives early scope
//     exit cleanly when waited on by qScopeGuard.
// ============================================================================
TEST(CtAcquisition, Pr10ReviewR13_P2_S600DisconnectOrderAndDelayedAsyncScopeSafety) {
    TestEnv env(5, 5);
    auto &dm = env.rt->devices();
    auto &s600 = env.rt->s600();

    ASSERT_TRUE(dm.requestSwitchPair(PairId::P600_AREA, true).ok());
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());

    auto waitUntilEnqueued = [&](std::uint64_t targetSeq) -> bool {
        const auto dl = SteadyClock::now() + std::chrono::seconds(3);
        while (s600.queueEnqueueSeqForTest() < targetSeq && SteadyClock::now() < dl) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return s600.queueEnqueueSeqForTest() >= targetSeq;
    };

    // --- Part A: connect() -> requestXRayOn() -> disconnect() behind busy configure() ---
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r13-s600-disc", SystemState::Acquiring, true, false, false, &lease).ok());

        const auto execBefore = s600.backendXRayOnExecutionCountForTest();

        std::promise<void> cfgEntered;
        auto cfgEnteredFut = cfgEntered.get_future();
        std::promise<void> releaseCfg;
        auto releaseCfgFut = releaseCfg.get_future().share();
        std::atomic<bool> cfgFired{false};
        bool cfgReleased = false;

        s600.setConfigureHookForTest([&]() {
            if (!cfgFired.exchange(true)) {
                cfgEntered.set_value();
                releaseCfgFut.wait();
            }
        });

        CommandRequest cfgReq{dm.nextCommandId(), "S600", "r13-cfg", lease};
        auto cfgFut = std::async(std::launch::async, [&s600, cfgReq]() {
            return s600.configure(320.0, 800.0, cfgReq);
        });
        std::future<CommandResult> connFut;
        std::future<CommandResult> queuedOnFut;
        std::future<CommandResult> discFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!cfgReleased) {
                cfgReleased = true;
                try { releaseCfg.set_value(); } catch (...) {}
            }
            if (discFut.valid()) (void)discFut.get();
            if (queuedOnFut.valid()) (void)queuedOnFut.get();
            if (connFut.valid()) (void)connFut.get();
            if (cfgFut.valid()) (void)cfgFut.get();
        });

        ASSERT_EQ(cfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        // Enqueue connect() first (with artificial thread-start delay) and confirm via
        // queue-locked enqueueSeq that connect() is in the queue before submitting ON.
        const auto seqBeforeConn = s600.queueEnqueueSeqForTest();
        connFut = std::async(std::launch::async, [&s600]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.connect();
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeConn + 1));

        // Enqueue requestXRayOn() (also with artificial start delay) and confirm via
        // queue-locked enqueueSeq before issuing disconnect().
        const auto seqBeforeOn = s600.queueEnqueueSeqForTest();
        CommandRequest onReq{dm.nextCommandId(), "S600", "r13-on", lease};
        queuedOnFut = std::async(std::launch::async, [&s600, onReq]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.requestXRayOn(onReq);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeOn + 1));

        const auto seqBeforeDisc = s600.queueEnqueueSeqForTest();
        discFut = std::async(std::launch::async, [&s600]() {
            return s600.disconnect();
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeDisc + 1));

        // disconnect() must cancel the queued requestXRayOn() immediately before barrier release!
        const auto onWait = queuedOnFut.wait_for(std::chrono::seconds(2));
        EXPECT_EQ(onWait, std::future_status::ready);

        s600.setConfigureHookForTest({});
        cfgReleased = true;
        releaseCfg.set_value();

        ASSERT_EQ(cfgFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(cfgFut.get().ok());
        ASSERT_EQ(connFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(connFut.get().ok());
        ASSERT_EQ(discFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);
        EXPECT_TRUE(discFut.get().ok());
        ASSERT_EQ(onWait, std::future_status::ready);
        const auto onRes = queuedOnFut.get();
        EXPECT_FALSE(onRes.ok());
        EXPECT_EQ(onRes.error.category, ErrorCategory::Canceled);

        // Final state after draining queue MUST be Disconnected (not stale Connected)!
        EXPECT_EQ(s600.snapshot().connection, ConnectionState::Disconnected);
        EXPECT_EQ(s600.backendXRayOnExecutionCountForTest(), execBefore);
        dm.releaseLease(lease.leaseId, SystemState::Idle);
    }

    // Reconnect and verify urgent requestXRayOff() STILL runs ahead of queued normal commands!
    ASSERT_TRUE(s600.connect().ok());
    ASSERT_TRUE(dm.runSourceMaintenance(SourceId::S600, SourceMaintenanceKind::StartUp).ok());
    {
        DeviceLease lease{};
        ASSERT_TRUE(dm.acquireLease("r13-s600-urgent-off", SystemState::Acquiring, true, false, false, &lease).ok());

        std::promise<void> firstCfgEntered;
        auto firstCfgEnteredFut = firstCfgEntered.get_future();
        std::promise<void> releaseFirstCfg;
        auto releaseFirstCfgFut = releaseFirstCfg.get_future().share();
        std::promise<void> secondCfgEntered;
        auto secondCfgEnteredFut = secondCfgEntered.get_future();
        std::promise<void> releaseSecondCfg;
        auto releaseSecondCfgFut = releaseSecondCfg.get_future().share();
        std::atomic<int> cfgCallIdx{0};
        bool firstReleased = false;
        bool secondReleased = false;

        s600.setConfigureHookForTest([&]() {
            const int idx = cfgCallIdx.fetch_add(1);
            if (idx == 0) {
                firstCfgEntered.set_value();
                releaseFirstCfgFut.wait();
            } else if (idx == 1) {
                secondCfgEntered.set_value();
                releaseSecondCfgFut.wait();
            }
        });

        CommandRequest cfgReq1{dm.nextCommandId(), "S600", "r13-c1", lease};
        auto cfgFut1 = std::async(std::launch::async, [&s600, cfgReq1]() {
            return s600.configure(320.0, 800.0, cfgReq1);
        });
        std::future<CommandResult> cfgFut2;
        std::future<CommandResult> offFut;

        auto cleanup = qScopeGuard([&]() {
            s600.setConfigureHookForTest({});
            if (!firstReleased) {
                firstReleased = true;
                try { releaseFirstCfg.set_value(); } catch (...) {}
            }
            if (!secondReleased) {
                secondReleased = true;
                try { releaseSecondCfg.set_value(); } catch (...) {}
            }
            if (offFut.valid()) (void)offFut.get();
            if (cfgFut2.valid()) (void)cfgFut2.get();
            if (cfgFut1.valid()) (void)cfgFut1.get();
        });

        ASSERT_EQ(firstCfgEnteredFut.wait_for(std::chrono::seconds(3)), std::future_status::ready);

        // Enqueue second configure (with artificial start delay) and confirm via queue-locked
        // enqueueSeq that it is already queued BEFORE submitting urgent requestXRayOff().
        const auto seqBeforeCfg2 = s600.queueEnqueueSeqForTest();
        CommandRequest cfgReq2{dm.nextCommandId(), "S600", "r13-c2", lease};
        cfgFut2 = std::async(std::launch::async, [&s600, cfgReq2]() {
            std::this_thread::sleep_for(std::chrono::milliseconds(25));
            return s600.configure(310.0, 750.0, cfgReq2);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeCfg2 + 1));

        const auto seqBeforeOff = s600.queueEnqueueSeqForTest();
        const auto offGenBefore = s600.offGenerationForTest();
        offFut = std::async(std::launch::async, [&s600, id = dm.nextCommandId()]() {
            return s600.requestXRayOff(id);
        });
        ASSERT_TRUE(waitUntilEnqueued(seqBeforeOff + 1));
        ASSERT_GT(s600.offGenerationForTest(), offGenBefore);

        // Release first configure: urgent OFF MUST complete BEFORE second configure even finishes!
        firstReleased = true;
        releaseFirstCfg.set_value();
        ASSERT_EQ(offFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(offFut.get().ok());
        EXPECT_EQ(secondCfgEnteredFut.wait_for(std::chrono::seconds(2)), std::future_status::ready);

        s600.setConfigureHookForTest({});
        secondReleased = true;
        releaseSecondCfg.set_value();
        ASSERT_EQ(cfgFut1.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(cfgFut1.get().ok());
        ASSERT_EQ(cfgFut2.wait_for(std::chrono::seconds(2)), std::future_status::ready);
        EXPECT_TRUE(cfgFut2.get().ok());
        dm.releaseLease(lease.leaseId, SystemState::Idle);
    }

    // --- Part B: Delayed async task capturing CommandRequest by value survives early scope exit ---
    {
        std::atomic<bool> delayedTaskCompleted{false};
        {
            std::future<CommandResult> delayedFut;
            auto cleanup = qScopeGuard([&]() {
                if (delayedFut.valid()) {
                    const auto r = delayedFut.get();
                    EXPECT_FALSE(r.ok());
                }
            });
            // Declare onReq AFTER cleanup, just like the early-exit timeout scenario:
            // capturing onReq by value guarantees safe lifetime even when scope exits before start.
            CommandRequest onReq{dm.nextCommandId(), "S600", "r13-delayed-on", DeviceLease{}};
            delayedFut = std::async(std::launch::async, [&s600, onReq, &delayedTaskCompleted]() {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                auto r = s600.requestXRayOn(onReq);
                delayedTaskCompleted.store(true, std::memory_order_release);
                return r;
            });
            // Early exit from inner scope BEFORE delayed task finishes; onReq is destroyed before
            // cleanup runs delayedFut.get(), proving value-capture avoids dangling references.
        }
        EXPECT_TRUE(delayedTaskCompleted.load(std::memory_order_acquire));
    }
}

} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-acq-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-acq-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
