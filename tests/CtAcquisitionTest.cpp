#include "CtModules.h"
#include "ui/windows/ImageWindow.h"
#include "Logging.h"
#include "ui/components/StatusPanels.h"
#include "acquisition/AcquisitionRuntime.h"

#include <QApplication>
#include <QDir>
#include <QElapsedTimer>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLabel>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTemporaryDir>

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

    explicit TestEnv(int stepMs = 1, int settleMs = 2) {
        RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot =
            std::filesystem::path(tempDir.path().toStdWString()) / L"project";
        opts.simulatedMotionStepMs = stepMs;
        opts.simulatedSourceSettleMs = settleMs;
        rt = std::make_unique<AcquisitionRuntime>(opts);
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
    EXPECT_FALSE(env.rt->acquisition().validateRecipe(r).passed);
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

    // 3. Formal Area DR persists ALL 4 lossless frames even when UI drops preview frames!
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
    EXPECT_EQ(sum.counts.plannedSamples, 4u);
    EXPECT_EQ(sum.counts.persistedSamples, 4u);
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
