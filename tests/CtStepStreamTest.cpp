#include "CtAcquisitionTestHarness.h"
#include "acquisition/AreaFrameStream.h"
#include "acquisition/AreaTrajectory.h"

#include <QJsonDocument>
#include <QJsonObject>

namespace {
using namespace ct::acq;
using namespace ct_acq_test;

ScanRecipe heldStep() {
    ScanRecipe r;
    r.kind = ScanKind::AreaStepCT;
    r.projectionCount = 4;
    r.keepXRayOnBetweenSteps = true;
    r.areaRoi = {true,2,3,30,24};
    return r;
}

TEST(CtTrajectory, StepRejectsDriftOfNonMovingAxes) {
    TestEnv env;
    env.homeRequiredAxes();
    auto *motion=env.rt->devices().motion();
    const auto start=motion->snapshot();
    auto recipe=heldStep();
    auto unready=start;
    for (auto &axis:unready.axes) if (axis.id==AxisId::DZ) axis.inPosition=false;
    EXPECT_FALSE(validateAreaTrajectory(recipe,unready,*motion).ok());
    for (auto pattern : {CtScanPattern::StandardCircular,CtScanPattern::TxOffset}) {
        recipe.scanPattern=pattern;
        const auto verify=[&](const MotionSnapshot &s) {
            return verifyStepPosition(recipe,start,s,*motion,0,start.axis(AxisId::TR)->position).ok();
        };
        ASSERT_TRUE(verify(start));
        for (auto id:{AxisId::TX,AxisId::SZ,AxisId::DZ}) {
            auto drift=start;
            for (auto &axis:drift.axes) if (axis.id==id) axis.position+=1.0;
            EXPECT_FALSE(verify(drift));
        }
    }
}

TEST(CtTrajectory, StepWindowExcludesBacklogTransitionAndConfiguredDiscards) {
    const auto sampleTime = [](int us) { return SteadyClock::time_point(std::chrono::microseconds(us)); };
    StepFrameWindow window(sampleTime(20),2);
    for (int i : {10,20,21,22,23}) EXPECT_FALSE(window.select(sampleTime(i)));
    EXPECT_TRUE(window.select(sampleTime(24)));
    EXPECT_TRUE(window.select(sampleTime(25)));
    StepFrameWindow next(sampleTime(50),0);
    EXPECT_FALSE(next.select(sampleTime(49)));
    EXPECT_FALSE(next.select(sampleTime(51)));
    EXPECT_TRUE(next.select(sampleTime(52)));
}

TEST(CtTrajectory, StepUsesOneBeamOneEpochAndOnlySettledSamples) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &service = env.rt->acquisition();
    auto &source = env.rt->s300();
    auto &det = env.rt->d4343();
    auto r = heldStep();
    r.rateHz = 20;
    r.scanSpanDeg = 4;
    r.startAngleDeg = 359;
    r.settleTimeMs = 90;
    r.framesPerProjection = 2;
    r.discardFrames = 2;
    const auto initial = source.xrayOnRequestCountForTest();
    std::atomic<int> stops{0};
    det.setStopHookForTest([&] { ++stops; });
    auto reset = qScopeGuard([&] { det.setStopHookForTest({}); });
    const auto started = service.startRun(r);
    ASSERT_TRUE(started.ok()) << started.error.message;
    const auto result = service.waitForCurrentRun();
    ASSERT_EQ(result.state,RunState::Completed) << result.terminationReason;
    EXPECT_EQ(source.xrayOnRequestCountForTest(),initial+1);
    EXPECT_EQ(stops.load(),1);
    EXPECT_FALSE(det.snapshot().acquiring);
    EXPECT_TRUE(source.snapshot().confirmedXRayOff());
    EXPECT_EQ(result.counts.persistedSamples,8u);
    QDir index(QString::fromStdWString((result.runDirectory/"index").wstring()));
    qint64 epoch = 0, last = 0, count = 0;
    for (const auto &file : index.entryList({"samples-*.jsonl"},QDir::Files,QDir::Name)) {
        QFile f(index.filePath(file));
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        while (!f.atEnd()) {
            const auto row = QJsonDocument::fromJson(f.readLine()).object();
            if (!epoch) epoch = row["epoch"].toInteger();
            EXPECT_GT(epoch,0);
            EXPECT_EQ(row["epoch"].toInteger(),epoch);
            EXPECT_EQ(row["sequence"].toInteger(),count+1);
            EXPECT_TRUE(row["settledEncoder"].toBool());
            EXPECT_TRUE(row["trustedAssociation"].toBool());
            EXPECT_TRUE(row["xrayReady"].toBool());
            EXPECT_NEAR(std::remainder(row["actualAngleDeg"].toDouble()-359-count/2,360.),0.,0.01);
            const auto physical = row["deviceHardwareSequence"].toInteger();
            if (count%2) EXPECT_EQ(physical,last+1);
            else EXPECT_GE(physical-last,4);
            last = physical;
            ++count;
        }
    }
    EXPECT_EQ(count,8);
}

TEST(CtTrajectory, StepTxAndHelixSimulateSingleBeamButRejectAnyPhysicalDevice) {
    for (auto pattern : {CtScanPattern::TxOffset,CtScanPattern::Helical}) {
        TestEnv env;
        env.homeRequiredAxes();
        auto &service = env.rt->acquisition();
        auto &devices = env.rt->devices();
        auto &source = env.rt->s300();
        auto &det = env.rt->d4343();
        auto r = heldStep();
        r.scanPattern = pattern;
        r.discardFrames = 1;
        if (pattern == CtScanPattern::Helical) {
            r.trajectory.pitchMm = -1;
            ASSERT_TRUE(devices.setManualSzDzCoupling(true).ok());
        } else {
            r.trajectory.txOffsetMm = 8;
            ASSERT_TRUE(devices.moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm+8,5).ok());
        }
        auto *motion = devices.motion();
        const auto start = motion->snapshot();
        ASSERT_TRUE(service.stepBeamHoldAvailable(r));
        EXPECT_FALSE(validateAreaTrajectory(r,start,*motion).ok());
        for (int physical=0; physical<3; ++physical) {
            auto s = start;
            auto x = source.snapshot();
            auto d = det.snapshot();
            if (!physical) s.identity.simulated = false;
            if (physical == 1) x.identity.simulated = false;
            if (physical == 2) d.identity.simulated = false;
            EXPECT_FALSE(validateAreaTrajectory(r,s,*motion,&x,&d).ok());
        }
        const auto initial = source.xrayOnRequestCountForTest();
        const auto epoch = devices.allocateNextAcquisitionEpoch();
        const auto started = service.startRun(r);
        ASSERT_TRUE(started.ok()) << started.error.message;
        const auto result = service.waitForCurrentRun();
        ASSERT_EQ(result.state,RunState::Completed) << result.terminationReason;
        EXPECT_EQ(result.counts.persistedSamples,4u);
        EXPECT_EQ(source.xrayOnRequestCountForTest(),initial+1);
        EXPECT_EQ(devices.allocateNextAcquisitionEpoch(),epoch+2);
        EXPECT_FALSE(det.snapshot().acquiring);
        EXPECT_TRUE(source.snapshot().confirmedXRayOff());
        EXPECT_TRUE(motion->snapshot().allAxesStopped());
    }
}

TEST(CtTrajectory, StepPauseRestartsOnceWithANewEpoch) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &service = env.rt->acquisition();
    auto &source = env.rt->s300();
    auto &det = env.rt->d4343();
    auto r = heldStep();
    r.rateHz = 15;
    r.discardFrames = 1;
    const auto initial = source.xrayOnRequestCountForTest();
    ASSERT_TRUE(service.startRun(r).ok());
    ASSERT_TRUE(service.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(service,RunState::Paused));
    EXPECT_FALSE(det.snapshot().acquiring);
    EXPECT_TRUE(source.snapshot().confirmedXRayOff());
    EXPECT_EQ(source.xrayOnRequestCountForTest(),initial+1);
    ASSERT_TRUE(service.requestResume().ok());
    const auto result = service.waitForCurrentRun();
    ASSERT_EQ(result.state,RunState::Completed) << result.terminationReason;
    EXPECT_EQ(source.xrayOnRequestCountForTest(),initial+2);
    EXPECT_FALSE(det.snapshot().acquiring);
    EXPECT_TRUE(source.snapshot().confirmedXRayOff());
    QDir dir(QString::fromStdWString((result.runDirectory/"index").wstring()));
    QList<qint64> epochs;
    for (const auto &file : dir.entryList({"samples-*.jsonl"},QDir::Files,QDir::Name)) {
        QFile f(dir.filePath(file));
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        while (!f.atEnd()) epochs << QJsonDocument::fromJson(f.readLine()).object()["epoch"].toInteger();
    }
    ASSERT_EQ(epochs.size(),4);
    EXPECT_GT(epochs[0],0);
    EXPECT_GT(epochs[1],epochs[0]);
    EXPECT_EQ(epochs[1],epochs[2]);
    EXPECT_EQ(epochs[2],epochs[3]);
}

TEST(CtTrajectory, StepResumeRejectsExternalRotationBeforeRearming) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &service = env.rt->acquisition();
    auto &devices = env.rt->devices();
    auto &source = env.rt->s300();
    auto &motion = env.rt->motionAdapter();
    ASSERT_TRUE(motion.snapshot().identity.simulated);
    ASSERT_TRUE(service.startRun(heldStep()).ok());
    ASSERT_TRUE(service.requestPause().ok());
    ASSERT_TRUE(waitUntilRunState(service,RunState::Paused));
    const auto on = source.xrayOnRequestCountForTest();
    const auto lease = devices.activeLease();
    ASSERT_TRUE(lease);
    CommandRequest drift{devices.nextCommandId(),"TR","simulated drift",*lease};
    ASSERT_TRUE(motion.moveRelative(AxisId::TR,2,1,drift).ok());
    const auto position = motion.snapshot().axis(AxisId::TR)->position;
    ASSERT_TRUE(service.requestResume().ok());
    const auto result = service.waitForCurrentRun();
    EXPECT_EQ(result.state,RunState::Failed);
    EXPECT_EQ(result.counts.receivedSamples,1u);
    EXPECT_EQ(source.xrayOnRequestCountForTest(),on);
    EXPECT_DOUBLE_EQ(motion.snapshot().axis(AxisId::TR)->position,position);
    EXPECT_TRUE(source.snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
}

TEST(CtTrajectory, StepAbortDuringDiscardsDoesNotStoreOrRearm) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &service = env.rt->acquisition();
    auto &source = env.rt->s300();
    auto &det = env.rt->d4343();
    auto r = heldStep();
    r.discardFrames = 16;
    r.rateHz = 5;
    const auto initial = source.xrayOnRequestCountForTest();
    ASSERT_TRUE(service.startRun(r).ok());
    const auto deadline = SteadyClock::now()+std::chrono::seconds(3);
    while (!det.snapshot().acquiring && SteadyClock::now() < deadline)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(det.snapshot().acquiring);
    ASSERT_TRUE(service.requestStopOrAbort().ok());
    const auto result = service.waitForCurrentRun();
    EXPECT_EQ(result.state,RunState::Aborted);
    EXPECT_EQ(result.counts.receivedSamples,0u);
    EXPECT_EQ(source.xrayOnRequestCountForTest(),initial+1);
    EXPECT_FALSE(det.snapshot().acquiring);
    EXPECT_TRUE(source.snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
}

TEST(CtTrajectory, StepFailsOnLostDiscardFrameAndStops) {
    TestEnv env;
    env.homeRequiredAxes();
    auto r = heldStep();
    r.discardFrames = 3;
    auto &service = env.rt->acquisition();
    env.rt->d4343().setSimLoseFrameForTest(true);
    ASSERT_TRUE(service.startRun(r).ok());
    const auto result = service.waitForCurrentRun();
    EXPECT_EQ(result.state,RunState::Failed);
    EXPECT_EQ(result.terminationReason,"SequenceGap");
    EXPECT_EQ(result.counts.receivedSamples,0u);
    EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
}

} // namespace
