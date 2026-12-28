#include "CtAcquisitionTestHarness.h"
#include "acquisition/ContinuousReplay.h"
#include "acquisition/ContinuousLeadIn.h"
#include "acquisition/ContinuousTrajectory.h"
#include <QJsonDocument>
#include <QScopeGuard>
#include <QJsonArray>
#include "acquisition/AcquisitionDatabase.h"
#include "acquisition/AreaTrajectory.h"
#include "acquisition/FramePoseAssociator.h"
#include <QJsonObject>
#include "ui/components/ImageCanvas.h"
#include "ui/theme/ThemeManager.h"
#include "i18n/TranslatorLoader.h"
#include <QComboBox>
#include <QCryptographicHash>
#include <QDialogButtonBox>
#include <QDoubleSpinBox>
#include <QSpinBox>
#include <QMessageBox>
#include <QPushButton>

namespace {
using namespace ct::acq;
using namespace ct_acq_test;

TEST(CtTrajectory, ReceiptReplayNeverBecomesEncoderEvidence) {
    FramePoseAssociator history({5,20,1,3,0.1,0.1});
    ASSERT_TRUE(history.push({100,359,20,0,0}));
    EXPECT_EQ(history.associate(1,110).status,PoseStatus::MissingBracket);
    ASSERT_TRUE(history.push({110,361,21,1,0}));
    const auto first = history.associate(1,110);
    ASSERT_TRUE(first.sample);
    EXPECT_FALSE(first.publishable());
    EXPECT_DOUBLE_EQ(first.sample->trDeg,360);
    EXPECT_DOUBLE_EQ(first.sample->szMm,20.5);
    EXPECT_EQ(history.associate(3,111).status,PoseStatus::SequenceGap);
    EXPECT_EQ(history.associate(2,109).status,PoseStatus::InvalidTime);
    ASSERT_TRUE(history.push({180,362,22,2,0}));
    EXPECT_EQ(history.associate(2,145).status,PoseStatus::StaleFeedback);
    EXPECT_FALSE(history.push({180,363,22,2,0}));
    EXPECT_EQ(history.associate(2,146).status,PoseStatus::InvalidFeedback);
}

TEST(CtTrajectory, ReverseAndDrift) {
    const auto check=[](PoseSample next) {
        FramePoseAssociator history({0,20,-1,3,0.1,0.1});
        history.push({1,0,1,2,3});
        history.push(next);
        return history.associate(0,6).status;
    };
    EXPECT_EQ(check({11,-1,2,3,3}),PoseStatus::Estimated);
    EXPECT_EQ(check({11,1,2,3,3}),PoseStatus::RotationMismatch);
    EXPECT_EQ(check({11,-1,2,4,3}),PoseStatus::CouplingDrift);
    EXPECT_EQ(check({11,-1,2,3,4}),PoseStatus::TranslationDrift);
}

// Virtual clock. Feedback straddles the receipt minus the assumed mode latency.
constexpr ContinuousTiming testTiming{5000, 70000, 0.1, 0.05};

ScanRecipe freeRun(CtScanPattern pattern = CtScanPattern::StandardCircular, int direction = 1) {
    ScanRecipe r;
    r.kind = ScanKind::AreaContinuousCT;
    r.scanPattern = pattern;
    r.detectorModeId = 3;
    r.areaRoi = {true,1,0,2,2};
    r.rotationDirection = direction;
    r.startAngleDeg = 355;
    r.projectionCount = pattern == CtScanPattern::Helical ? 144 : 72;
    r.scanSpanDeg = 5.0 * r.projectionCount;
    if (pattern == CtScanPattern::Helical) r.trajectory.pitchMm = -3;
    if (pattern == CtScanPattern::TxOffset) r.trajectory.txOffsetMm = direction * 8;
    return r;
}

SteadyClock::time_point sampleTime(int us) {
    return SteadyClock::time_point(std::chrono::microseconds(us));
}

ImageFrame testProjection(int i) {
    ImageFrame f;
    f.identity.acquisitionEpoch = 7;
    f.identity.sequence = i + 1;
    f.identity.deviceHardwareSequence = 500 + i;
    f.timing.hostMonotonic = sampleTime(10005 + i*100);
    f.width = 4;
    f.height = 2;
    f.strideBytes = 8;
    f.imageMap = DetectorImageProfile{}.resolve(4,2);
    f.pixels = std::make_shared<const std::vector<std::uint16_t>>(
        std::initializer_list<std::uint16_t>{0,1,2,3,4,5,6,7});
    f.previewSource = f.pixels;
    return f;
}

MotionSnapshot telemetry(const ScanRecipe &r, double i) {
    MotionSnapshot s;
    s.updatedAt = sampleTime(10000 + int(i*100));
    s.connection = ConnectionState::Connected;
    s.connectionEpoch = 9;
    s.quality = DataQuality::Fresh;
    s.szDzCoupled = s.szDzCouplingOwned = s.szDzCouplingAvailable = r.scanPattern == CtScanPattern::Helical;
    const double z = r.trajectory.pitchMm*i/72;
    const auto axis = [&](int slot, AxisId id, double pos) {
        auto &a = s.axes[slot];
        a.id = id;
        a.configured = a.enabled = a.homed = true;
        a.quality = DataQuality::Fresh;
        a.updatedAt = s.updatedAt;
        a.position = pos;
    };
    axis(0,AxisId::TR,std::fmod(3600 + 355 + r.rotationDirection*i*5,360.));
    axis(1,AxisId::SZ,1+z);
    axis(2,AxisId::DZ,9+z);
    axis(3,AxisId::TX,AreaTrajectory::txCenterMm + r.trajectory.txOffsetMm);
    return s;
}

TEST(CtTrajectory, PlcFramesDropLeadInAndFreezeMeasuredPhase) {
    for (auto pattern:{CtScanPattern::StandardCircular,CtScanPattern::TxOffset,CtScanPattern::Helical})
        for (int d:{-1,1}) {
            auto r=freeRun(pattern,d);
            ContinuousFrameStream stream(r,testTiming,7,9,true);
            for (int i=-2;i<int(r.projectionCount);++i) {
                auto f=testProjection(i+2);
                f.timing.hostMonotonic=sampleTime(10005+i*100+20);
                ASSERT_EQ(stream.feedback(telemetry(r,i)),PoseStatus::Accepted);
                ASSERT_EQ(stream.submit(std::move(f),3),PoseStatus::WaitingForFeedback);
                const auto status=stream.feedback(telemetry(r,i+0.5));
                auto image=stream.take();
                if (i<0) {
                    EXPECT_EQ(status,PoseStatus::Accepted);
                    EXPECT_FALSE(image);
                    continue;
                }
                ASSERT_EQ(status,PoseStatus::Estimated);
                ASSERT_TRUE(image);
                EXPECT_FALSE(image->association.trusted);
                EXPECT_EQ(image->identity.deviceHardwareSequence,502+i);
                EXPECT_NEAR(*image->association.actualAngleDeg,projectionAngleDeg(r,i)+d,1e-7);
            }
            EXPECT_EQ(stream.finish(),PoseStatus::Complete);
        }
    const auto r=freeRun();
    ContinuousFrameStream late(r,testTiming,7,9,true);
    ASSERT_EQ(late.feedback(telemetry(r,0.75)),PoseStatus::Accepted);
    ASSERT_EQ(late.feedback(telemetry(r,1.25)),PoseStatus::Accepted);
    EXPECT_EQ(late.submit(testProjection(1),3),PoseStatus::AngleDeviation);
    ContinuousFrameStream gap(r,testTiming,7,9,true);
    ASSERT_EQ(gap.feedback(telemetry(r,-0.5)),PoseStatus::Accepted);
    auto old=testProjection(0);
    old.timing.hostMonotonic=sampleTime(9500);
    ASSERT_EQ(gap.submit(std::move(old),3),PoseStatus::Accepted);
    EXPECT_EQ(gap.submit(testProjection(2),3),PoseStatus::SequenceGap);
}

TEST(CtTrajectory, PlcSpeedRequiresSustainedVelocityAndMeasuredTravel) {
    for (double d:{1.,-1.}) {
        auto point=[d](int ms,double velocity=10.,double shift=0.) {
            AxisState a;
            a.position=720+d*(ms*0.01-2+shift);
            a.velocity=d*velocity;
            a.moving=true;
            a.updatedAt=SteadyClock::time_point{}+std::chrono::milliseconds(ms);
            return a;
        };
        ContinuousSpeedGate good(720,d*10),slow(720,d*10),drift(720,d*10),late(720,d*10);
        for (int ms=0;ms<200;ms+=25) {
            EXPECT_TRUE(good.updatePlc(point(ms)));
            EXPECT_FALSE(good.entered());
            EXPECT_TRUE(slow.updatePlc(point(ms,9.0)));
            EXPECT_TRUE(drift.updatePlc(point(ms,10.,-ms*0.002)));
            if (ms>=125) EXPECT_TRUE(late.updatePlc(point(ms)));
        }
        EXPECT_FALSE(late.updatePlc(point(200)));
        EXPECT_FALSE(slow.updatePlc(point(200)));
        EXPECT_FALSE(drift.updatePlc(point(200,10.,0.2)));
        EXPECT_TRUE(good.updatePlc(point(200)));
        EXPECT_TRUE(good.entered());
        EXPECT_FALSE(good.updatePlc(point(225,9.5)));
        EXPECT_FALSE(good.entered());
    }
}

TEST(CtTrajectory, HardwareSavesPreserveDamagedOrNewerDeploymentAndRuntime) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    QFile file(dir.filePath("hardware.json"));
    const auto path=file.fileName().toStdWString();
    RuntimeOptions opts;
    opts.projectRoot=dir.filePath("project").toStdWString();
    opts.hardwareConfigPath=path;
    AcquisitionRuntime runtime(opts);
    runtime.devices().setActiveUser("engineer",UserRole::MaintenanceEngineer,false);
    ASSERT_TRUE(runtime.devices().disconnectDetector(DetectorId::D4343).ok());
    ASSERT_TRUE(runtime.devices().disconnectSource(SourceId::S300).ok());
    auto detector=runtime.d4343().options();
    auto source=runtime.s300().currentOptions();
    const auto oldDetector=detector.expectedSerial, oldSource=source.expectedSerial;
    detector.expectedSerial="new-detector";
    source.expectedSerial="new-source";
    for (const QByteArray data:{"", "[1]", "{", "{}", R"({"formatVersion":2,"future":42})",
            R"({"formatVersion":1,"freeRunningCt":[{}]})"}) {
        ASSERT_TRUE(file.open(QIODevice::WriteOnly|QIODevice::Truncate));
        ASSERT_EQ(file.write(data),data.size());
        file.close();
        EXPECT_FALSE(saveD4343HardwareConfigFile(path,detector).ok());
        EXPECT_FALSE(saveS300HardwareConfigFile(path,source).ok());
        EXPECT_FALSE(saveMotionHardwareConfigFile(path,std::nullopt).ok());
        OpcUaMotionOptions plc;
        plc.endpointUrl="opc.tcp://127.0.0.1:4840";
        EXPECT_FALSE(runtime.reconfigureMotionOpcUa(plc,true).ok());
        EXPECT_FALSE(runtime.motionAdapter().currentOpcUaOptions());
        EXPECT_FALSE(runtime.motionStartupAutoConnect());
        EXPECT_FALSE(runtime.reconfigureD4343(detector,true).ok());
        EXPECT_FALSE(runtime.reconfigureS300(source,true).ok());
        EXPECT_EQ(runtime.d4343().options().expectedSerial,oldDetector);
        EXPECT_EQ(runtime.s300().currentOptions().expectedSerial,oldSource);
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_EQ(file.readAll(),data);
        file.close();
    }
    ASSERT_TRUE(file.open(QIODevice::WriteOnly|QIODevice::Truncate));
    file.write(R"({"formatVersion":1,"custom":42})");
    file.close();
    const auto detectorResult=runtime.reconfigureD4343(detector,true);
    ASSERT_TRUE(detectorResult.ok())<<detectorResult.error.message;
    const auto sourceResult=runtime.reconfigureS300(source,true);
    ASSERT_TRUE(sourceResult.ok())<<sourceResult.error.message;
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    EXPECT_EQ(QJsonDocument::fromJson(file.readAll()).object().value("custom").toInt(),42);
}

TEST(CtTrajectory, PlcTimingRequiresMatchedPhysicalDevicesAndMode) {
    QTemporaryDir dir;
    QFile file(dir.filePath("hardware.json"));
    const auto write=[&](const QByteArray &data) {
        ASSERT_TRUE(file.open(QIODevice::WriteOnly|QIODevice::Truncate));
        file.write(data);
        file.close();
    };
    const QByteArray row=R"({"detectorSerial":"bench","modeId":3,"rateHz":10,"latencyNs":5000000,"maxGapNs":100000000})";
    const QByteArray begin=R"({"formatVersion":1,"freeRunningCt":[)";
    const auto path=file.fileName().toStdWString();
    RuntimeOptions opts;
    write(begin+row+"]}");
    ASSERT_TRUE(saveD4343HardwareConfigFile(path,{}).ok());
    ASSERT_TRUE(loadHardwareConfigFile(path,opts).ok());
    ASSERT_EQ(opts.flightCalibrations.size(),1u);
    write(begin+row+","+row+"]}");
    EXPECT_FALSE(loadHardwareConfigFile(path,opts).ok());
    ASSERT_EQ(opts.flightCalibrations.size(),1u);
    auto r=freeRun();
    r.rateHz=10;
    DetectorSnapshot det;
    det.identity.serialNumber="bench";
    det.selectedModeId=3;
    det.activeConfig.rateHz=10;
    det.capabilities.known=true;
    DetectorModeCap mode;
    mode.modeId=3;
    mode.supportedTriggers={TriggerMode::FreeRunning};
    det.capabilities.modes.push_back(mode);
    MotionSnapshot m;
    SourceSnapshot src;
    m.identity.hardwareConfirmed=det.identity.hardwareConfirmed=src.identity.hardwareConfirmed=true;
    m.controlEnabled=m.plcSafety.configured=true;
    auto &s=m.plcSafety;
    for (auto *signal:{&s.doorClosed,&s.doorKeyPermit,&s.emergencyStopReleased,
                      &s.emergencyLimitReleased,&s.interlockReady}) {
        signal->value=true;
        signal->quality=DataQuality::Fresh;
        signal->updatedAt=SteadyClock::now();
    }
    configureFlight(r,det,opts.flightCalibrations);
    EXPECT_TRUE(validateFlightDevices(r,m,src,det,opts.flightCalibrations).ok());
    EXPECT_FALSE(validateFlightDevices(r,m,src,det,{}).ok());
    det.identity.simulated=true;
    EXPECT_FALSE(validateFlightDevices(r,m,src,det,opts.flightCalibrations).ok());
    det.identity.simulated=false;
    det.identity.serialNumber="other";
    EXPECT_FALSE(validateFlightDevices(r,m,src,det,opts.flightCalibrations).ok());
    det.identity.serialNumber="bench";
    r.freeRunningTiming->latencyNs=0;
    EXPECT_FALSE(validateFlightDevices(r,m,src,det,opts.flightCalibrations).ok());
}

TEST(CtTrajectory, ContinuousStreamAcceptsSimulated4343FreeRunningFrames) {
    TestEnv env(1,1);
    auto &devices = env.rt->devices();
    auto &det = env.rt->d4343();
    DeviceLease lease{};
    ASSERT_TRUE(devices.acquireLease("p3",SystemState::Acquiring,false,true,false,&lease).ok());
    const auto cleanup = qScopeGuard([&] {
        (void)det.stop();
        devices.releaseLease(lease.leaseId,SystemState::Idle);
    });
    CommandRequest req{devices.nextCommandId(),"D4343","p3",lease};
    DetectorConfigureParams cfg;
    cfg.modeId = det.snapshot().selectedModeId;
    cfg.trigger = TriggerMode::FreeRunning;
    cfg.policy = QueuePolicy::Lossless;
    cfg.areaReceiveQueue = true;
    cfg.rateHz = 10;
    cfg.targetCount = 3;
    ASSERT_TRUE(det.configure(cfg,req).ok());
    ASSERT_TRUE(det.prepare(req).ok());
    const auto epoch = devices.allocateNextAcquisitionEpoch();
    ASSERT_TRUE(det.start(epoch,req).ok());
    auto r = freeRun();
    r.projectionCount = 3;
    r.detectorModeId = cfg.modeId;
    ContinuousFrameStream stream(r,{0,1000000000,0.1,0.05},epoch,9);
    for (int i = 0; i < 3; ++i) {
        auto f = det.pollFrame(std::chrono::seconds(2));
        ASSERT_TRUE(f);
        const auto time = f->timing.hostMonotonic;
        auto s = telemetry(r,0);
        const auto feed = [&](int side) {
            s.updatedAt = time + std::chrono::microseconds(side);
            for (auto &axis : s.axes) axis.updatedAt = s.updatedAt;
            s.axes[0].position = 355 + i*120 + side;
            return stream.feedback(s);
        };
        ASSERT_EQ(feed(-1),PoseStatus::Accepted);
        ASSERT_EQ(stream.submit(std::move(*f),cfg.modeId),PoseStatus::WaitingForFeedback);
        ASSERT_EQ(feed(1),PoseStatus::Estimated);
        const auto output = stream.take();
        ASSERT_TRUE(output);
        EXPECT_EQ(output->timing.hostMonotonic,time);
        EXPECT_EQ(output->pixels->size(),4u);
        EXPECT_FALSE(output->association.trusted);
        EXPECT_DOUBLE_EQ(output->association.actualAngleDeg.value(),355+i*120);
    }
    EXPECT_EQ(stream.finish(),PoseStatus::Complete);
}

TEST(CtTrajectory, ContinuousFramesCropAndPersistUntrustedInBothDirections) {
    for (auto pattern : {CtScanPattern::StandardCircular, CtScanPattern::TxOffset, CtScanPattern::Helical}) {
        for (int direction : {-1,1}) {
            const auto r = freeRun(pattern,direction);
            ContinuousFrameStream stream(r,testTiming,7,9);
            QTemporaryDir temp;
            ASSERT_TRUE(temp.isValid());
            RunStore store;
            ASSERT_TRUE(store.createRun(temp.path().toStdWString(),"passive",r,{},r.projectionCount).ok());
            for (int i = 0; i < int(r.projectionCount); ++i) {
                ASSERT_EQ(stream.feedback(telemetry(r,i-0.25)),PoseStatus::Accepted);
                if (i % 2) {
                    ASSERT_EQ(stream.feedback(telemetry(r,i+0.25)),PoseStatus::Accepted);
                    ASSERT_EQ(stream.submit(testProjection(i),3),PoseStatus::Estimated);
                } else {
                    ASSERT_EQ(stream.submit(testProjection(i),3),PoseStatus::WaitingForFeedback);
                    EXPECT_FALSE(stream.take());
                    ASSERT_EQ(stream.feedback(telemetry(r,i+0.25)),PoseStatus::Estimated);
                }
                auto output = stream.take();
                ASSERT_TRUE(output);
                EXPECT_FALSE(stream.take());
                EXPECT_FALSE(output->previewSource);
                EXPECT_EQ(*output->pixels,(std::vector<std::uint16_t>{1,2,5,6}));
                EXPECT_EQ(output->imageMap.x,1);
                EXPECT_EQ(output->timing.feedbackMonotonic,sampleTime(10025+i*100));
                const auto &a = output->association;
                EXPECT_FALSE(a.trusted);
                EXPECT_EQ(a.kind,AssociationKind::BestEffortOrder);
                EXPECT_NEAR(a.actualAngleDeg.value(),355+direction*i*5,1e-8);
                EXPECT_NEAR(a.actualTxMm.value(),AreaTrajectory::txCenterMm + r.trajectory.txOffsetMm,1e-8);
                EXPECT_NEAR(a.actualSzMm.value(),1+r.trajectory.pitchMm*i/72,1e-8);
                EXPECT_NEAR(a.actualDzMm.value(),9+r.trajectory.pitchMm*i/72,1e-8);
                ASSERT_TRUE(store.appendFrame(*output).ok());
            }
            ASSERT_EQ(stream.finish(),PoseStatus::Complete);
            EXPECT_EQ(stream.submit(testProjection(int(r.projectionCount)),3),PoseStatus::Complete);
            EXPECT_FALSE(stream.take());
            ASSERT_TRUE(store.flushAndCommitChunk().ok());
            EXPECT_EQ(store.committedSampleCount(),r.projectionCount);
            const auto dir = QString::fromStdWString(store.currentRunDirectory().wstring());
            QFile index(dir+"/index/samples-000001.jsonl");
            ASSERT_TRUE(index.open(QIODevice::ReadOnly));
            const auto row = QJsonDocument::fromJson(index.readLine()).object();
            EXPECT_FALSE(row["trustedAssociation"].toBool(true));
            EXPECT_FALSE(row["settledEncoder"].toBool(true));
            EXPECT_EQ(row["hostReceiptNs"].toInteger(),10005000);
            EXPECT_EQ(row["feedbackNs"].toInteger(),10025000);
            EXPECT_EQ(QFileInfo(dir+"/data/chunk-000001.bin").size(),8*r.projectionCount);
        }
    }
}

TEST(CtTrajectory, ContinuousStreamLatchesFirstFailureAndDropsPendingPixels) {
    const auto r = freeRun(CtScanPattern::Helical);
    auto reject = [&](auto change, PoseStatus error) {
        ContinuousFrameStream stream(r,testTiming,7,9);
        ASSERT_EQ(stream.feedback(telemetry(r,-0.25)),PoseStatus::Accepted);
        ASSERT_EQ(stream.submit(testProjection(0),3),PoseStatus::WaitingForFeedback);
        auto bad = telemetry(r,0.25);
        change(bad);
        EXPECT_EQ(stream.feedback(bad),error);
        EXPECT_EQ(stream.feedback(telemetry(r,0.25)),error);
        EXPECT_EQ(stream.submit(testProjection(1),3),error);
        EXPECT_EQ(stream.finish(),error);
        EXPECT_FALSE(stream.take());
    };
    reject([](auto &s){ ++s.connectionEpoch; },PoseStatus::InvalidEpoch);
    reject([](auto &s){ s.reconnectPending = true; },PoseStatus::InvalidFeedback);
    reject([](auto &s){ s.axes[0].quality = DataQuality::Stale; },PoseStatus::InvalidFeedback);
    reject([](auto &s){ s.axes[3].updatedAt = {}; },PoseStatus::InvalidFeedback);
    reject([](auto &s){ s.szDzConfirmationRequired = true; },PoseStatus::CouplingDrift);
    reject([](auto &s){ s.axes[3].position += 0.06; },PoseStatus::TranslationDrift);
    reject([](auto &s){ s.axes[0].position -= 0.5; },PoseStatus::AngleDeviation);
    reject([](auto &s){ s.axes[0].position -= 3; },PoseStatus::RotationMismatch);
    reject([](auto &s){ s.axes[2].position += 0.1; },PoseStatus::CouplingDrift);
}

TEST(CtTrajectory, ContinuousStreamRejectsIncompleteOverflowAndChangedFrame) {
    const auto r = freeRun();
    ContinuousFrameStream partial(r,testTiming,7,9);
    EXPECT_EQ(partial.finish(),PoseStatus::IncompleteScan);
    ContinuousFrameStream pending(r,testTiming,7,9);
    EXPECT_EQ(pending.submit(testProjection(0),3),PoseStatus::WaitingForFeedback);
    EXPECT_EQ(pending.finish(),PoseStatus::MissingBracket);
    ContinuousFrameStream over(r,testTiming,7,9);
    EXPECT_EQ(over.submit(testProjection(0),3),PoseStatus::WaitingForFeedback);
    EXPECT_EQ(over.submit(testProjection(1),3),PoseStatus::FrameOverflow);
    EXPECT_FALSE(over.take());
    const auto next = [&](ImageFrame f, int mode = 3) {
        ContinuousFrameStream stream(r,testTiming,7,9);
        stream.feedback(telemetry(r,-0.25));
        stream.feedback(telemetry(r,0.25));
        stream.submit(testProjection(0),3);
        EXPECT_TRUE(stream.take());
        return stream.submit(std::move(f),mode);
    };
    EXPECT_EQ(next(testProjection(0)),PoseStatus::SequenceGap);
    EXPECT_EQ(next(testProjection(1),2),PoseStatus::FrameIdentityChanged);
    auto f = testProjection(1);
    f.timing.hostMonotonic = testProjection(0).timing.hostMonotonic;
    EXPECT_EQ(next(f),PoseStatus::InvalidTime);
    f = testProjection(1);
    f.identity.sequence = 3;
    EXPECT_EQ(next(f),PoseStatus::SequenceGap);
    f = testProjection(1);
    f.identity.deviceHardwareSequence = 502;
    EXPECT_EQ(next(f),PoseStatus::SequenceGap);
    f = testProjection(1);
    f.identity.acquisitionEpoch++;
    EXPECT_EQ(next(f),PoseStatus::FrameIdentityChanged);
    f = testProjection(1);
    f.imageMap.flipX = true;
    EXPECT_EQ(next(f),PoseStatus::FrameIdentityChanged);
    f = testProjection(1);
    f.pixels.reset();
    EXPECT_EQ(next(f),PoseStatus::InvalidFrame);
    f = testProjection(1);
    f.recordingOverflowAfter = true;
    EXPECT_EQ(next(f),PoseStatus::FrameOverflow);
}

TEST(CtTrajectory, ContinuousReplayAllDirectionsWithWrapAndModeChecks) {
    for (auto pattern : {CtScanPattern::StandardCircular, CtScanPattern::TxOffset, CtScanPattern::Helical}) {
        for (int direction : {-1,1}) {
            const auto r = freeRun(pattern,direction);
            const int n = int(r.projectionCount);
            QJsonArray frames,samples;
            for (int i=0; i<n; ++i) {
                const auto t = 10000 + 100*i;
                frames.append(QJsonObject{{"sequence",i+1},{"hostReceiptNs",t+5},{"modeId",3},{"epoch",7}});
                for (double f : {-0.25,0.25}) {
                    const auto s = telemetry(r,i+f);
                    samples.append(QJsonArray{t+int(f*100),s.axis(AxisId::TR)->position,
                        s.axis(AxisId::SZ)->position,s.axis(AxisId::DZ)->position,s.axis(AxisId::TX)->position});
                }
            }
            QJsonObject trace{{"schemaVersion",1},{"pattern",toString(pattern)},{"modeId",3},{"epoch",7},
                {"count",n},{"startDeg",355},{"spanDeg",n*5},{"direction",direction},
                {"pitchMm",r.trajectory.pitchMm},{"txOffsetMm",r.trajectory.txOffsetMm},
                {"angleToleranceDeg",0.1},{"liftToleranceMm",0.05},
                {"latencyNs",5},{"maxGapNs",70},{"frames",frames},{"feedback",samples}};
            const auto result=replayContinuous(trace);
            ASSERT_TRUE(result["validReplay"].toBool())<<result["reason"].toString().toStdString();
            EXPECT_FALSE(result["publishable"].toBool(true));
            const auto last=result["poses"].toArray().last().toObject();
            EXPECT_NEAR(last["angleDeg"].toDouble(),355+direction*(n-1)*5,1e-6);
            EXPECT_NEAR(last["szMm"].toDouble(),1+r.trajectory.pitchMm*(n-1)/72.,1e-6);
            EXPECT_FALSE(last["poseTrusted"].toBool(true));
            auto bad=trace;
            bad["maxGapNs"]=30;
            EXPECT_EQ(replayContinuous(bad)["reason"].toString(),"StaleFeedback");
            bad=trace;
            auto broken=samples;
            auto shifted=broken[5].toArray();
            shifted[2]=4.0;
            broken[5]=shifted;
            bad["feedback"]=broken;
            EXPECT_EQ(replayContinuous(bad)["reason"].toString(),"CouplingDrift");
            bad=trace;
            auto frame=frames[4].toObject();
            frame["sequence"]=4;
            frames[4]=frame;
            bad["frames"]=frames;
            EXPECT_EQ(replayContinuous(bad)["reason"].toString(),"SequenceGap");
            frame["modeId"]=2;
            frames[4]=frame;
            bad["frames"]=frames;
            EXPECT_EQ(replayContinuous(bad)["reason"].toString(),"FrameIdentityChanged");
        }
    }
}

ScanRecipe step(CtScanPattern pattern) {
    ScanRecipe r;
    r.kind=ScanKind::AreaStepCT;
    r.scanPattern=pattern;
    r.projectionCount=4;
    r.areaRoi={true,2,3,30,24};
    r.settleTimeMs=0;
    return r;
}

ScanRecipe diagnosticFlight(CtScanPattern pattern = CtScanPattern::StandardCircular) {
    auto r = step(pattern);
    r.kind = ScanKind::AreaContinuousCT;
    r.freeRunningTiming = ContinuousTiming{0,250000000,6,0.1};
    r.continuousAngularVelDegPerSec = 60;
    r.rateHz = 2;
    r.projectionCount = 12;
    r.areaRoi = {true,1,1,16,12};
    if (pattern == CtScanPattern::TxOffset) r.trajectory.txOffsetMm = 8;
    if (pattern == CtScanPattern::Helical) {
        r.trajectory.pitchMm = -1;
        r.rotationDirection = -1;
    }
    return r;
}

TEST(CtTrajectory, FreeRunningLeadInRejectsUnsteadyOrLateEntry) {
    for (double d : {1.,-1.}) {
        const auto sample = [d](double distance, int ms, double velocity = 10.) {
            AxisState tr;
            tr.moving = true;
            tr.position = 360 + d*distance;
            tr.velocity = d*velocity;
            tr.updatedAt = SteadyClock::time_point{} + std::chrono::milliseconds(ms);
            return tr;
        };
        ContinuousSpeedGate good(360,10*d);
        EXPECT_TRUE(good.update(sample(-10,0,0)));
        EXPECT_TRUE(good.update(sample(-2,900)));
        EXPECT_TRUE(good.update(sample(-1,1000)));
        EXPECT_FALSE(good.entered());
        EXPECT_TRUE(good.update(sample(0,1100)));
        EXPECT_TRUE(good.entered());
        EXPECT_FALSE(good.update(sample(1,1200,8)));
        EXPECT_FALSE(good.entered());
        EXPECT_FALSE(good.update(sample(2,1300)));

        ContinuousSpeedGate late(360,10*d);
        EXPECT_TRUE(late.update(sample(-0.8,100)));
        EXPECT_TRUE(late.update(sample(-0.4,140)));
        EXPECT_FALSE(late.update(sample(0,180)));
        ContinuousSpeedGate slipping(360,10*d);
        EXPECT_TRUE(slipping.update(sample(-2,100)));
        EXPECT_TRUE(slipping.update(sample(-1,200)));
        EXPECT_FALSE(slipping.update(sample(0,350))); // speed channel alone says OK
    }
}

TEST(CtTrajectory, FreeRunningLeadInChecksReverseTravelAndPitch) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm,5).ok());
    ASSERT_TRUE(dm.setManualSzDzCoupling(true).ok());
    auto &motion = *dm.motion();
    auto r = diagnosticFlight(CtScanPattern::Helical);
    for (int d : {1,-1}) {
        r.rotationDirection = d;
        for (double pitch : {1.,-1.}) {
            r.trajectory.pitchMm = pitch;
            auto s = motion.snapshot();
            const auto plan = ContinuousLeadIn::plan(r,s,motion);
            EXPECT_DOUBLE_EQ(plan.positioning.rotationDeg,-10*d);
            EXPECT_DOUBLE_EQ(plan.positioning.liftMm,-pitch/36);
            EXPECT_DOUBLE_EQ(plan.scan.rotationDeg,370*d);
            EXPECT_NEAR(plan.scan.liftMm+plan.positioning.liftMm,pitch,1e-12);
            EXPECT_NEAR(plan.scan.rotationDeg/plan.scan.equivalentCruiseSec(),60*d,1e-10);
            EXPECT_TRUE(validateAreaTrajectory(r,s,motion).ok());
            for (auto &a : s.axes) {
                if (a.id == AxisId::SZ || a.id == AxisId::DZ) {
                    const auto cfg = motion.axisConfig(a.id);
                    a.position = pitch > 0 ? cfg.minSoftLimit : cfg.maxSoftLimit;
                }
            }
            EXPECT_FALSE(validateAreaTrajectory(r,s,motion).ok());
            s = motion.snapshot();
            for (auto &a : s.axes) {
                if (a.id == AxisId::TR) {
                    const auto cfg = motion.axisConfig(a.id);
                    a.position = d > 0 ? cfg.minSoftLimit : cfg.maxSoftLimit;
                }
            }
            EXPECT_FALSE(validateAreaTrajectory(r,s,motion).ok());
        }
    }
}

TEST(CtTrajectory, FreeRunningExecutorPreflightAndRecipeIsolation) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq = env.rt->acquisition();
    auto r = diagnosticFlight();
    const auto original = recipeToJson(r,true);
    ScanRecipe decoded;
    ASSERT_TRUE(recipeFromJson(original,&decoded,nullptr,false));
    EXPECT_EQ(decoded.freeRunningTiming,r.freeRunningTiming);
    auto bad = original;
    auto t = bad["freeRunningTiming"].toObject();
    t["modeId"] = 1;
    bad["freeRunningTiming"] = t;
    EXPECT_FALSE(recipeFromJson(bad,&decoded,nullptr,false));
    EXPECT_FALSE(acq.startRun(r).ok()); // TX has not been aligned.
    ASSERT_TRUE(env.rt->devices().moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm,5).ok());
    ASSERT_TRUE(acq.validateRecipe(r).passed);
    QTemporaryDir out;
    EXPECT_FALSE(acq.startSavedRun(r,{out.path(),"tif","tif"}).ok());
    const auto reject = [&](auto change) {
        auto invalid = r;
        change(invalid);
        EXPECT_FALSE(acq.startRun(invalid).ok());
        EXPECT_FALSE(acq.isRunningOrPaused());
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
    };
    reject([](auto &v){ v.trigger = TriggerMode::ExternalHardware; });
    reject([](auto &v){ v.detectorModeId = 1; });
    reject([](auto &v){ v.rateHz = 5; });
    // 90 deg/s is within the velocity limit but requires 11.25 degrees to accelerate.
    reject([](auto &v){ v.projectionCount = 8; v.continuousAngularVelDegPerSec = 90; });
    reject([](auto &v){ v.freeRunningTiming->maxGapNs = 0; });
    reject([](auto &v){ v.freeRunningTiming->latencyNs = 500000000; });
    reject([](auto &v){ v.freeRunningTiming->angleToleranceDeg = 23; });
    reject([](auto &v){ v.startAngleDeg = 180; });
    reject([](auto &v){ v = diagnosticFlight(CtScanPattern::Helical); });
    reject([](auto &v){ v = diagnosticFlight(CtScanPattern::TxOffset); });
}

TEST(CtTrajectory, FreeRunningExecutorThreeTrajectoriesNoEncoderTriggers) {
    for (auto pattern : {CtScanPattern::StandardCircular,CtScanPattern::TxOffset,CtScanPattern::Helical}) {
        SCOPED_TRACE(toString(pattern));
        TestEnv env;
        env.homeRequiredAxes();
        auto &dm = env.rt->devices();
        auto &acq = env.rt->acquisition();
        auto r = diagnosticFlight(pattern);
        if (pattern == CtScanPattern::TxOffset) {
            DetectorConfigureParams cfg;
            cfg.modeId = 1;
            cfg.rateHz = r.rateHz;
            ASSERT_TRUE(dm.configureDetector(DetectorId::D4343,cfg).ok());
            r.detectorModeId = dm.detector(DetectorId::D4343)->snapshot().selectedModeId;
            ASSERT_EQ(r.detectorModeId,1);
            r.freeRunningTiming->latencyNs = 30000000;
            // The calibration for mode 0 must not authorize a binned acquisition.
            EXPECT_FALSE(acq.validateRecipe(r).passed);
            auto &catalog = env.rt->catalog();
            auto cal = catalog.calibration(r.pair,catalog.pairProfile(r.pair).calibrationVersion);
            ASSERT_TRUE(cal.has_value());
            cal->detectorModeId = r.detectorModeId;
            cal->binX = cal->binY = 2;
            catalog.upsertCalibration(*cal);
        }
        const double tx = AreaTrajectory::txCenterMm + r.trajectory.txOffsetMm;
        ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::TX,tx,5).ok());
        if (pattern == CtScanPattern::Helical) {
            ASSERT_TRUE(dm.moveAxisRelative(AxisId::DZ,1,1).ok());
            ASSERT_TRUE(dm.setManualSzDzCoupling(true).ok());
        }
        const auto initial = dm.motion()->snapshot();
        const auto started = acq.startRun(r);
        ASSERT_TRUE(started.ok()) << started.error.message;
        const auto result = acq.waitForCurrentRun();
        ASSERT_EQ(result.state,RunState::Completed) << result.terminationReason;
        EXPECT_FALSE(result.counts.hardwareTriggers);
        EXPECT_EQ(result.counts.receivedSamples,r.projectionCount);
        EXPECT_EQ(result.counts.persistedSamples,r.projectionCount);
        const auto end = dm.motion()->snapshot();
        EXPECT_TRUE(end.allAxesStopped());
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_EQ(end.emittedTriggerCount,0u);
        EXPECT_DOUBLE_EQ(end.axis(AxisId::TR)->position,360*r.rotationDirection);
        EXPECT_DOUBLE_EQ(end.axis(AxisId::TX)->position,tx);
        for (auto id : {AxisId::SZ,AxisId::DZ})
            EXPECT_DOUBLE_EQ(end.axis(id)->position,initial.axis(id)->position+r.trajectory.pitchMm);
        if (pattern == CtScanPattern::Helical) EXPECT_TRUE(end.verifiedSzDzLink());
        const auto dir = QString::fromStdWString(result.runDirectory.wstring());
        EXPECT_EQ(QFileInfo(dir+"/data/chunk-000001.bin").size(),16*12*2*r.projectionCount);
        QFile index(dir+"/index/samples-000001.jsonl");
        ASSERT_TRUE(index.open(QIODevice::ReadOnly));
        for (unsigned i=0; i<r.projectionCount; ++i) {
            const auto row = QJsonDocument::fromJson(index.readLine()).object();
            ASSERT_FALSE(row.isEmpty());
            EXPECT_FALSE(row["trustedAssociation"].toBool(true));
            EXPECT_FALSE(row["settledEncoder"].toBool(true));
            EXPECT_FALSE(row.contains("triggerId"));
            EXPECT_EQ(row["sequence"].toInt(),int(i+1));
            EXPECT_NEAR(row["actualAngleDeg"].toDouble(),projectionAngleDeg(r,i),6);
            if (!i) EXPECT_GE(r.rotationDirection*(row["actualAngleDeg"].toDouble()-r.startAngleDeg),0.0);
            EXPECT_NEAR(row["actualSzMm"].toDouble(),initial.axis(AxisId::SZ)->position+projectionLiftMm(r,i),0.1);
        }
    }
}

TEST(CtTrajectory, FreeRunningLeadInDoesNotCollectBeforeEntry) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm = env.rt->devices();
    auto &acq = env.rt->acquisition();
    ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm,5).ok());
    auto r = diagnosticFlight();
    r.projectionCount = 36;
    r.continuousAngularVelDegPerSec = 20;
    r.freeRunningTiming->angleToleranceDeg = 2;
    r.rotationDirection = -1;
    ASSERT_TRUE(acq.startRun(r).ok());
    bool sawLead = false, sawEntry = false;
    const auto deadline = SteadyClock::now()+std::chrono::seconds(5);
    while (SteadyClock::now() < deadline && acq.isRunningOrPaused()) {
        const auto s = dm.motion()->snapshot();
        const auto &tr = *s.axis(AxisId::TR);
        if (s.trajectoryActive && tr.velocity < 0 && tr.position > 3) {
            sawLead = true;
            EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
            EXPECT_DOUBLE_EQ(tr.targetPosition,-360);
        }
        if (env.rt->d4343().snapshot().acquiring) {
            sawEntry = true;
            const auto now = dm.motion()->snapshot();
            EXPECT_LE(now.axis(AxisId::TR)->position,0);
            EXPECT_NEAR(now.axis(AxisId::TR)->velocity,-20,0.2);
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(sawLead);
    EXPECT_TRUE(sawEntry);
    EXPECT_TRUE(acq.requestStopOrAbort().ok());
    EXPECT_EQ(acq.waitForCurrentRun().state,RunState::Aborted);
    EXPECT_TRUE(dm.motion()->snapshot().allAxesStopped());
    EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
}

TEST(CtTrajectory, FreeRunningExecutorAbortAndLostFrameStopAllDevices) {
    for (const bool loseFrame : {false,true}) {
        TestEnv env;
        env.homeRequiredAxes();
        auto &acq = env.rt->acquisition();
        auto &dm = env.rt->devices();
        ASSERT_TRUE(dm.moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm,5).ok());
        const auto started = acq.startRun(diagnosticFlight());
        ASSERT_TRUE(started.ok()) << started.error.message;
        const auto timeout = SteadyClock::now() + std::chrono::seconds(3);
        while (!dm.motion()->snapshot().trajectoryActive && SteadyClock::now() < timeout)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        ASSERT_TRUE(dm.motion()->snapshot().trajectoryActive);
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_DOUBLE_EQ(dm.motion()->snapshot().axis(AxisId::TR)->targetPosition,-10.0);
        if (loseFrame) env.rt->d4343().setSimLoseFrameForTest(true);
        else ASSERT_TRUE(acq.requestStopOrAbort().ok());
        const auto result = acq.waitForCurrentRun();
        if (loseFrame) EXPECT_EQ(result.terminationReason,"SequenceGap");
        EXPECT_EQ(result.state,loseFrame ? RunState::Failed : RunState::Aborted) << result.terminationReason;
        EXPECT_TRUE(dm.motion()->snapshot().allAxesStopped());
        EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
        EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
        EXPECT_LT(result.counts.persistedSamples,result.counts.plannedSamples);
    }
}

TEST(CtTrajectory, TxOffsetIsSeparateFromDetectorOffset) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &acq=env.rt->acquisition();
    auto r=step(CtScanPattern::TxOffset);
    r.trajectory.txOffsetMm=env.rt->devices().motion()->snapshot().axis(AxisId::TX)->position-AreaTrajectory::txCenterMm;
    auto json=recipeToJson(r,true);
    ScanRecipe decoded;
    ASSERT_TRUE(recipeFromJson(json,&decoded,nullptr,false));
    EXPECT_EQ(decoded.trajectory,r.trajectory);
    EXPECT_EQ(decoded.scanPattern,r.scanPattern);
    json.remove("areaTrajectory");
    EXPECT_FALSE(recipeFromJson(json,&decoded,nullptr,false));
    r.trajectory.txOffsetMm+=1;
    EXPECT_FALSE(acq.validateRecipe(r).passed);
    r.trajectory.txOffsetMm-=1;
    r.detectorOffsetXMm=1;
    EXPECT_FALSE(acq.validateRecipe(r).passed);
    r.detectorOffsetXMm=0;
    auto started=acq.startRun(r);
    ASSERT_TRUE(started.ok())<<started.error.message;
    auto completed=acq.waitForCurrentRun();
    EXPECT_EQ(completed.state,RunState::Completed)<<completed.terminationReason;
}

TEST(CtTrajectory, CircularRotationKeepsVerifiedStationaryLink) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &devices=env.rt->devices();
    ASSERT_TRUE(devices.setManualSzDzCoupling(true).ok());
    auto r=step(CtScanPattern::StandardCircular);
    auto &service=env.rt->acquisition();
    r.keepXRayOnBetweenSteps=true;
    EXPECT_FALSE(service.validateRecipe(r).passed);
    r.keepXRayOnBetweenSteps=false;
    const auto result=service.startRun(r);
    ASSERT_TRUE(result.ok())<<result.error.message;
    EXPECT_EQ(service.waitForCurrentRun().state,RunState::Completed);
    EXPECT_TRUE(devices.motion()->snapshot().verifiedSzDzLink());
}

TEST(CtTrajectory, LinkedHelixKeepsInitialDifferenceAndDoesNotReleaseGear) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm=env.rt->devices();
    auto &acq=env.rt->acquisition();
    auto r=step(CtScanPattern::Helical);
    r.trajectory.pitchMm=2;
    r.rotationDirection=-1;
    EXPECT_FALSE(acq.validateRecipe(r).passed);
    ASSERT_TRUE(dm.moveAxisRelative(AxisId::DZ,1.0,0.5).ok());
    ASSERT_TRUE(dm.setManualSzDzCoupling(true).ok());
    const auto start=dm.motion()->snapshot();
    ASSERT_TRUE(start.verifiedSzDzLink());
    auto bad=r;
    bad.trajectory.pitchMm=1e7;
    EXPECT_FALSE(acq.validateRecipe(bad).passed);
    bad=r;
    bad.kind=ScanKind::AreaContinuousCT;
    EXPECT_FALSE(acq.validateRecipe(bad).passed);
    QTemporaryDir output;
    r.framesPerProjection=2;
    auto started=acq.startSavedRun(r,{output.path(),"tif","tif"});
    ASSERT_TRUE(started.ok())<<started.error.message;
    auto completed=acq.waitForCurrentRun();
    ASSERT_EQ(completed.state,RunState::Completed)<<completed.terminationReason;
    const auto dir=completed.runDirectory;
    const auto info=readJsonFile(dir/"Acquisition.json");
    EXPECT_EQ(info["width"].toInt(),30);
    EXPECT_EQ(info["height"].toInt(),24);
    EXPECT_FALSE(std::filesystem::exists(dir/"VG_Reconstruction.json"));
    QFile poses(QString::fromStdWString((dir/"ProjectionPoses.jsonl").wstring()));
    ASSERT_TRUE(poses.open(QIODevice::ReadOnly));
    for (int i=0;i<4;++i) {
        const auto row=QJsonDocument::fromJson(poses.readLine()).object();
        ASSERT_EQ(row["projectionIndex"].toInt(),i+1);
        QFile file(QString::fromStdWString(dir.wstring())+"/"+row["file"].toString());
        ASSERT_TRUE(file.open(QIODevice::ReadOnly));
        EXPECT_EQ(QCryptographicHash::hash(file.readAll(),QCryptographicHash::Sha256).toHex(),
                  row["sha256"].toString().toLatin1());
        const auto frames=row["sourceFrames"].toArray();
        ASSERT_EQ(frames.size(),2);
        for (auto frame : frames) {
            EXPECT_NEAR(frame.toObject()["actualSzMm"].toDouble(),start.axis(AxisId::SZ)->position+0.5*i,1e-6);
            EXPECT_NEAR(frame.toObject()["actualDzMm"].toDouble(),start.axis(AxisId::DZ)->position+0.5*i,1e-6);
        }
    }
    EXPECT_TRUE(poses.atEnd());
    auto end=dm.motion()->snapshot();
    EXPECT_TRUE(end.verifiedSzDzLink());
    for (auto id:{AxisId::SZ,AxisId::DZ})
        EXPECT_NEAR(end.axis(id)->position-start.axis(id)->position,1.5,1e-6);
}
TEST(CtTrajectory, DesktopDoesNotPromoteLegacyAccounts) {
    TestEnv env;
    auto &auth=env.rt->auth();
    auth.requireEngineeringAccounts();
    EXPECT_TRUE(auth.isLocked());
    EXPECT_TRUE(env.rt->devices().isSessionLocked());
    EXPECT_FALSE(auth.applyStartupDefaultRole(UserRole::Operator));
    EXPECT_FALSE(auth.authenticate("operator","operator").ok);
    EXPECT_TRUE(auth.isLocked());
    for (const auto &user : auth.users()) EXPECT_NE(user.role, UserRole::Operator);
    const auto path=qEnvironmentVariable("CT_STEP_SNAPSHOTS");
    if (!path.isEmpty()) {
        ASSERT_TRUE(QDir().mkpath(path));
        ct::i18n::installTranslators(*qApp,QStringLiteral("zh_CN"));
        ct::theme::apply(*qApp);
        ct::ui::LoginDialog login(&auth);
        login.show();
        QApplication::processEvents();
        EXPECT_TRUE(login.grab().save(path+"/login.png"));
    }
    ASSERT_TRUE(auth.authenticate("engineer","engineer").ok);
    EXPECT_EQ(env.rt->devices().currentRole(),UserRole::MaintenanceEngineer);
    EXPECT_FALSE(auth.hasPermission(ct::security::Permission::ManageUsers));
    auth.logout();
    EXPECT_TRUE(auth.isLocked());
    EXPECT_TRUE(env.rt->devices().isSessionLocked());
}
TEST(CtTrajectory, PreviewCropAndModeChange) {
    TestEnv env;
    env.homeRequiredAxes();
    ASSERT_TRUE(env.rt->devices().moveAxisAbsolute(AxisId::TX,AreaTrajectory::txCenterMm,5).ok());
    const auto path = qEnvironmentVariable("CT_STEP_SNAPSHOTS");
    if (!path.isEmpty()) {
        ASSERT_TRUE(QDir().mkpath(path));
        ct::i18n::installTranslators(*qApp,QStringLiteral("zh_CN"));
        ct::theme::apply(*qApp);
    }
    ct::ScanRecipePanel panel(env.rt.get());
    auto *trajectory = panel.findChild<QComboBox *>("StepTrajectory");
    auto *review = panel.findChild<QPushButton *>("ReviewProjectionRoi");
    ASSERT_TRUE(trajectory && review);
    for (auto *combo : panel.findChildren<QComboBox *>()) {
        if (combo->count() == 6) combo->setCurrentIndex(combo->findData(int(ScanKind::AreaStepCT)));
    }
    trajectory->setCurrentIndex(trajectory->findData(int(CtScanPattern::StandardCircular)));
    EXPECT_TRUE(panel.buildRecipeFromUi().keepXRayOnBetweenSteps);
    if (!path.isEmpty()) {
        panel.resize(390,800);
        panel.show();
        QApplication::processEvents();
        ASSERT_TRUE(panel.grab().save(path+"/circle.png"));
    }
    trajectory->setCurrentIndex(trajectory->findData(int(CtScanPattern::Helical)));
    EXPECT_FALSE(panel.buildRecipeFromUi().keepXRayOnBetweenSteps);
    ASSERT_EQ(panel.buildRecipeFromUi().kind,ScanKind::AreaStepCT);
    ASSERT_EQ(panel.buildRecipeFromUi().scanPattern,CtScanPattern::Helical);
    if (!path.isEmpty()) {
        panel.resize(390,800);
        panel.show();
        for (int theme : {1,2}) {
            ct::theme::applyAppearance(theme);
            QApplication::processEvents();
            ASSERT_TRUE(panel.grab().save(path+QString("/step%1.png").arg(theme)));
        }
    }
    PreviewImagePacket p;
    p.kind=ScanKind::AreaPreview;
    p.pair=env.rt->devices().activePair();
    p.runId="preview";
    p.width=96;
    p.height=80;
    p.imageMap={96,80,0,false,false,0,0,96,80};
    auto data=std::make_shared<std::vector<uint16_t>>(96*80,10000);
    for (int y=20;y<60;++y) for (int x=24;x<72;++x) (*data)[y*96+x]=40000;
    p.pixels=data;
    panel.rememberPreview(p);
    QTimer::singleShot(0,&panel,[&] {
        auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        ASSERT_TRUE(dialog);
        ct::ImageCanvas *canvas=nullptr;
        for (auto *w : dialog->children()) if (auto *c=dynamic_cast<ct::ImageCanvas *>(w)) canvas=c;
        auto *buttons=dialog->findChild<QDialogButtonBox *>();
        if (!canvas || !buttons) { dialog->reject(); FAIL(); }
        ct::proc::MeasurementItem item;
        item.id=canvas->document()->allocateMeasurementId();
        item.kind=ct::proc::MeasurementKind::Rectangle;
        item.points={QPointF(2,3),QPointF(18,15)};
        canvas->document()->addMeasurementDirect(item);
        canvas->invalidateOverlay();
        if (!path.isEmpty()) EXPECT_TRUE(dialog->grab().save(path+"/roi.png"));
        buttons->button(QDialogButtonBox::Ok)->click();
        if (dialog->isVisible()) dialog->reject();
    });
    review->click();
    EXPECT_EQ(panel.buildRecipeFromUi().areaRoi,(AreaScanRoi{true,2,3,16,12}));
    auto *flow=panel.findChild<QComboBox *>("ScanFlow");
    auto *sync=panel.findChild<QComboBox *>("ContinuousSync");
    ASSERT_TRUE(flow && sync);
    flow->setCurrentIndex(flow->findData(int(ScanKind::AreaContinuousCT)));
    auto *count=panel.findChild<QSpinBox *>("ScanSampleCount");
    auto *run=panel.findChild<QPushButton *>("StartRecipe");
    ASSERT_TRUE(count && run);
    auto *pitch=panel.findChild<QDoubleSpinBox *>("AreaPitch");
    auto *offset=panel.findChild<QDoubleSpinBox *>("AreaTxOffset");
    ASSERT_TRUE(pitch && offset);
    pitch->setValue(1);
    offset->setValue(8);
    count->setValue(60);
    ASSERT_FALSE(sync->isHidden());
    ASSERT_FALSE(review->isHidden());
    for (const auto pattern:{CtScanPattern::StandardCircular,CtScanPattern::TxOffset,CtScanPattern::Helical}) {
        trajectory->setCurrentIndex(trajectory->findData(int(pattern)));
        const auto flight=panel.buildRecipeFromUi();
        ASSERT_TRUE(flight.freeRunningTiming);
        EXPECT_EQ(flight.trigger,TriggerMode::FreeRunning);
        EXPECT_EQ(flight.scanPattern,pattern);
        EXPECT_DOUBLE_EQ(flight.trajectory.txOffsetMm,pattern==CtScanPattern::TxOffset?8:0);
        EXPECT_DOUBLE_EQ(flight.trajectory.pitchMm,pattern==CtScanPattern::Helical?1:0);
        EXPECT_TRUE(validContinuousPlan(flight,*flight.freeRunningTiming));
        EXPECT_EQ(flight.areaRoi,(AreaScanRoi{true,2,3,16,12}));
        EXPECT_EQ(flight.framesPerProjection,1u);
        EXPECT_EQ(flight.averageFrames,1u);
        EXPECT_EQ(flight.discardFrames,0u);
        EXPECT_DOUBLE_EQ(flight.continuousAngularVelDegPerSec,
                         flight.scanSpanDeg*flight.rateHz/flight.projectionCount);
        EXPECT_FALSE(panel.buildRecipeFromUi(true).freeRunningTiming);
        if (!path.isEmpty()) {
            QApplication::processEvents();
            ASSERT_TRUE(panel.grab().save(path+QString("/flight%1.png").arg(int(pattern))));
        }
    }
    trajectory->setCurrentIndex(trajectory->findData(int(CtScanPattern::StandardCircular)));
    panel.refreshFromRuntime();
    const auto recipe=panel.buildRecipeFromUi();
    const auto pre=env.rt->acquisition().validateRecipe(recipe);
    ASSERT_TRUE(pre.passed) << ::testing::PrintToString(pre.blockingReasons);
    ASSERT_TRUE(run->isEnabled());
    auto answer=[&](QMessageBox::StandardButton button) {
        QTimer::singleShot(0,&panel,[button] {
            auto *dialog=qobject_cast<QMessageBox *>(QApplication::activeModalWidget());
            ASSERT_TRUE(dialog);
            if (auto *choice=dialog->button(button)) choice->click();
            else {dialog->reject(); FAIL();}
        });
        run->click();
    };
    answer(QMessageBox::No);
    ASSERT_FALSE(env.rt->acquisition().activeRunSummary().has_value());
    answer(QMessageBox::Yes);
    const auto result=env.rt->acquisition().waitForCurrentRun();
    ASSERT_EQ(result.state,RunState::Completed) << result.terminationReason;
    EXPECT_EQ(result.counts.persistedSamples,60u);
    EXPECT_FALSE(result.counts.hardwareTriggers);
    EXPECT_EQ(QFileInfo(QString::fromStdWString(result.runDirectory.wstring())+"/data/chunk-000001.bin").size(),16*12*2*60);
    EXPECT_TRUE(env.rt->devices().motion()->snapshot().allAxesStopped());
    EXPECT_TRUE(env.rt->s300().snapshot().confirmedXRayOff());
    EXPECT_FALSE(env.rt->d4343().snapshot().acquiring);
    trajectory->setCurrentIndex(trajectory->findData(int(CtScanPattern::Helical)));
    sync->setCurrentIndex(sync->findData(int(TriggerMode::ExternalHardware)));
    const auto encoder=panel.buildRecipeFromUi();
    EXPECT_FALSE(encoder.freeRunningTiming);
    EXPECT_EQ(encoder.trigger,TriggerMode::ExternalHardware);
    EXPECT_EQ(encoder.scanPattern,CtScanPattern::StandardCircular);
    EXPECT_FALSE(encoder.areaRoi.enabled);
    flow->setCurrentIndex(flow->findData(int(ScanKind::AreaStepCT)));
    EXPECT_TRUE(sync->isHidden());
    EXPECT_FALSE(panel.buildRecipeFromUi().freeRunningTiming);
    EXPECT_EQ(panel.buildRecipeFromUi().scanPattern,CtScanPattern::Helical);
    // A new preview can propose the last rectangle, never inherit approval.
    p.runId="preview-next-angle";
    panel.rememberPreview(p);
    EXPECT_FALSE(panel.buildRecipeFromUi().areaRoi.enabled);
    QTimer::singleShot(0,&panel,[&] {
        auto *dialog=qobject_cast<QDialog *>(QApplication::activeModalWidget());
        ASSERT_TRUE(dialog);
        auto *buttons=dialog->findChild<QDialogButtonBox *>();
        if (!buttons) {dialog->reject(); FAIL();}
        buttons->button(QDialogButtonBox::Ok)->click();
        if (dialog->isVisible()) dialog->reject();
    });
    review->click();
    EXPECT_EQ(panel.buildRecipeFromUi().areaRoi,(AreaScanRoi{true,2,3,16,12}));
    p.imageMap.flipX=true;
    panel.rememberPreview(p);
    EXPECT_FALSE(panel.buildRecipeFromUi().areaRoi.enabled);
}
} // namespace
