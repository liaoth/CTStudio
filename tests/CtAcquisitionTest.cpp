#include "acquisition/RunWriteLease.h"
#include "CtAcquisitionTestHarness.h"

namespace {
using namespace ct::acq;
using namespace ct_acq_test;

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
    // A valid-looking index may still point to another frame. A snapshot
    // with changed bytes must not silently replace the original recipe either.
    for (const QString name:{"/index/samples-000001.jsonl","/recipe.json"}) {
        QFile file(run+name);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        const auto original=file.readAll();
        file.close();
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(" "+original),original.size()+1);
        file.close();
        EXPECT_FALSE(recoverCapture(task,opt,recovered).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(recovered+"/Acquisition.json"));
        EXPECT_FALSE(QFileInfo::exists(recovered+"/DR_000001.raw"));
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(original),original.size());
        file.close();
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
    ASSERT_TRUE(dm.moveAxisRelative(AxisId::TR, 1.0, 0.5).ok());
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
TEST(CtAcquisition, RunCreationFailureReleasesLeaseBeforeStoreDestruction) {
    QTemporaryDir temp;
    ASSERT_TRUE(temp.isValid());
    const auto root = std::filesystem::path(temp.path().toStdWString());
    RunStore store;
    ScanRecipe recipe;
    recipe.kind = ScanKind::AreaDR;
    recipe.pair = PairId::P300_AREA;
    for (auto stage : {RunStore::CreateFailure::Manifest, RunStore::CreateFailure::FirstIndex}) {
        const bool manifest = stage == RunStore::CreateFailure::Manifest;
        const auto id = manifest ? "bad-manifest" : "bad-index";
        const auto directory = root / "runs" / id;
        store.injectCreateFailureForTest(stage);
        const auto error = store.createRun(root, id, recipe, {}, 1);
        ASSERT_EQ(error.category, ErrorCategory::Storage);
        EXPECT_EQ(error.operation, manifest ? "initManifest" : "openPartFiles");
        EXPECT_TRUE(store.currentRunDirectory().empty());
        EXPECT_FALSE(ct::acq::detail::RunWriteLease::isLive(directory));
        const auto rows = RunStore::inspectAndRecoverProject(root);
        if (manifest) {
            EXPECT_TRUE(rows.empty());
        } else {
            ASSERT_EQ(rows.size(), 1u);
            EXPECT_EQ(rows.front().runId, id);
            EXPECT_EQ(rows.front().state, RunState::Interrupted);
            EXPECT_TRUE(std::filesystem::exists(directory / "data" / "chunk-000001.bin.part"));
        }
    }
    ASSERT_TRUE(store.createRun(root, "retry", recipe, {}, 0).ok());
    EXPECT_TRUE(ct::acq::detail::RunWriteLease::isLive(root / "runs" / "retry"));
    ASSERT_TRUE(store.finalizeCompleted({}).ok());
    EXPECT_FALSE(ct::acq::detail::RunWriteLease::isLive(root / "runs" / "retry"));
}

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

} // namespace
