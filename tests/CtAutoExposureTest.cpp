#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/AcquisitionDatabase.h"
#include "acquisition/AutoExposureSession.h"
#include "ui/dialogs/AutoExposureDialog.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/StatusPanels.h"
#include "ui/theme/ThemeManager.h"
#include "AppSettings.h"
#include <QApplication>
#include <QCheckBox>
#include <QComboBox>
#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QPushButton>
#include <QStandardPaths>
#include <QScrollArea>
#include <QScrollBar>
#include <QSpinBox>
#include <QTabWidget>
#include <QTemporaryDir>
#include <QTest>
#include "ui/dialogs/DetectorImagePage.h"
#include <QSpinBox>
#include <QCheckBox>
#include <QComboBox>
#include <gtest/gtest.h>
#include <cmath>
#include <limits>
#include <thread>
namespace {
using namespace ct::acq;
using namespace ct::acq::aeos;
struct Env {
    QTemporaryDir temp;
    AcquisitionRuntime rt{RuntimeOptions{.projectRoot=std::filesystem::path(temp.path().toStdWString())/L"project",.simulatedMotionStepMs=1,.simulatedSourceSettleMs=1}};
    explicit Env(bool home=true){EXPECT_TRUE(rt.auth().authenticate("engineer","engineer").ok);EXPECT_TRUE(rt.devices().requestSwitchPair(PairId::P300_AREA,false).ok());if(home)EXPECT_TRUE(rt.devices().homeAxis(AxisId::TR).ok());}
    Profile profile() {return *rt.catalog().autoExposureProfile("simulation-aeos");}
    Request request(){Request r;r.profileId="simulation-aeos";r.initialVoltageKv=200;r.budget=std::chrono::seconds(90);r.search=Search::Complete;return r;}
    void smallGrid(){auto p=profile();std::erase_if(p.nodes,[](const auto &n){return n.kv!=200&&n.kv!=220;});p.sampleFrames=2;p.rateHz=10;p.angleStepDeg=90;p.motionSpeedDegPerSec=30;ASSERT_TRUE(rt.catalog().setAutoExposureProfile(p).ok());}
};
bool settled(AutoExposureSession &s,int timeout=30000){const auto until=SteadyClock::now()+std::chrono::milliseconds(timeout);while(s.snapshot().working&&SteadyClock::now()<until){QApplication::processEvents();std::this_thread::sleep_for(std::chrono::milliseconds(5));}return !s.snapshot().working;}
std::vector<ImageFrame> frames(double kv=200,double ua=150,double angle=0) {
    std::vector<ImageFrame> fs;for(int k=1;k<=4;++k){ImageFrame f;f.width=120;f.height=90;f.valid=true;f.strideBytes=f.width*2;f.identity.acquisitionEpoch=17;f.identity.sequence=k;
        f.context.actualKv=kv;f.context.actualMicroAmp=ua;f.context.xrayReadyThroughout=true;f.corrections.rawUncorrected=true;
        f.pixels=std::make_shared<const std::vector<std::uint16_t>>(simulateProjection(f.width,f.height,kv,ua,angle,k));fs.push_back(f);}return fs;
}
TEST(Aeos, ActivePassSurvivesProjectSwitchWithoutInterruptedIndex) {
    Env e;
    e.smallGrid();
    auto &acq = e.rt.acquisition();
    auto &session = acq.autoExposure();
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    const auto view = session.snapshot();
    ASSERT_EQ(view.state, State::Ready);
    const auto root = std::filesystem::path(e.temp.path().toStdWString());
    const auto manifest = [&] {
        QFile file(view.result.reportDirectory + "/manifest.json");
        if (!file.open(QIODevice::ReadOnly)) return QString();
        return QJsonDocument::fromJson(file.readAll()).object()["state"].toString();
    };
    const auto switchBack = [&] {
        acq.setDefaultProjectRoot(root / L"other");
        acq.setDefaultProjectRoot(root / L"project");
    };
    ASSERT_EQ(manifest(), "Running");
    switchBack();
    EXPECT_EQ(session.snapshot().state, State::Ready);
    EXPECT_EQ(manifest(), "Running");
    EXPECT_TRUE(acq.runHistory().empty());
    EXPECT_TRUE(acq.runIndexStore().queryRuns().empty());
    session.cancel();
    ASSERT_TRUE(session.waitUntilStopped(std::chrono::seconds(5)));
    EXPECT_EQ(manifest(), "Aborted");
    for (const auto &row : acq.runIndexStore().queryRuns()) EXPECT_EQ(row.state, RunState::Aborted);
    switchBack();
    const auto rows = acq.runIndexStore().queryRuns();
    ASSERT_EQ(rows.size(), 1u);
    EXPECT_EQ(rows.front().state, RunState::Aborted);
    EXPECT_EQ(manifest(), "Aborted");
}

TEST(Aeos, RequiresUnlockedEngineerAndKeepsStopAvailable) {
    Env e;
    e.smallGrid();
    auto &session = e.rt.acquisition().autoExposure();
    e.rt.auth().logout();
    EXPECT_EQ(session.prepare(e.request()).error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.start().error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.movePreparation(15).error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.refreshPreparation().error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.setRegions({}).error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.verifyPosition("P", true).error.category, ErrorCategory::PermissionDenied);
    EXPECT_EQ(session.applyRecommendation(true).error.category, ErrorCategory::PermissionDenied);
    EXPECT_FALSE(session.active());
    EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());

    ASSERT_TRUE(e.rt.auth().authenticate("engineer", "engineer").ok);
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    ASSERT_EQ(session.snapshot().state, State::Ready);
    e.rt.auth().lockSession();
    EXPECT_EQ(session.start().error.category, ErrorCategory::PermissionDenied);
    ct::AutoExposureDialog dialog(&e.rt);
    dialog.refreshFromRuntime();
    EXPECT_FALSE(dialog.findChild<QPushButton *>("aeosPrepare")->isEnabled());
    session.cancel();
    ASSERT_TRUE(session.waitUntilStopped(std::chrono::seconds(5)));
    EXPECT_FALSE(e.rt.devices().activeLease());
    EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());

    ASSERT_TRUE(e.rt.auth().authenticate("engineer", "engineer").ok);
    bool lockedDuringPrepare = false;
    session.setOnChanged([&] {
        if (!lockedDuringPrepare && session.snapshot().state == State::Preparing) {
            lockedDuringPrepare = true;
            e.rt.auth().lockSession();
        }
    });
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    session.setOnChanged({});
    EXPECT_TRUE(lockedDuringPrepare);
    EXPECT_EQ(session.snapshot().state, State::Cancelled);
    EXPECT_FALSE(e.rt.devices().activeLease());
    EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}

TEST(Aeos, MetricsUseRawFramesAndRejectInvalidRegionsAndStaleData) {
    Env e;const auto p=e.profile();const auto fs=frames();const auto ref=simulationReference(120,90,200,200);QString error;
    const auto roi=detectRegions(fs.front(),ref,p,&error);ASSERT_TRUE(roi)<<error.toStdString();
    const auto a=analyze(fs,ref,*roi,p);ASSERT_TRUE(a.measurable)<<a.reason.toStdString();EXPECT_GT(a.temporalSnr,0);EXPECT_GT(a.predictedCtCnrLower,0);
    auto wrong=*roi;wrong.air=wrong.object;EXPECT_FALSE(validateRegions(wrong,120,90,p).isEmpty());
    wrong=*roi;wrong.air={61,44,5,5};EXPECT_FALSE(analyze(fs,ref,wrong,p).measurable);
    wrong=*roi;wrong.object={0,0,1,1};EXPECT_FALSE(analyze(fs,ref,wrong,p).measurable);
    wrong=*roi;wrong.object.x=999;EXPECT_FALSE(analyze(fs,ref,wrong,p).measurable);
    auto stale=fs;stale.back().identity.acquisitionEpoch++;EXPECT_FALSE(analyze(stale,ref,*roi,p).measurable);
    stale=fs;stale.back().corrections.rawUncorrected=false;EXPECT_FALSE(analyze(stale,ref,*roi,p).measurable);
    stale=fs;stale.back().context.actualKv=300;EXPECT_FALSE(analyze(stale,ref,*roi,p).measurable);
    auto bad=ref;bad.bad.assign(bad.bad.size(),1);EXPECT_FALSE(analyze(fs,bad,*roi,p).measurable);
    auto saturated=fs;auto px=std::make_shared<std::vector<std::uint16_t>>(*fs[0].pixels);(*px)[0]=65535;saturated[0].pixels=px;
    const auto sat=analyze(saturated,ref,*roi,p);EXPECT_FALSE(sat.qualityPassed);EXPECT_GT(sat.saturatedPixels,0);
}
TEST(AeosReview, QualityChecksMaterialRangeAndUncertaintyInsteadOfOnlyTheDarkestBin) {
    Env e;auto p=e.profile();auto fs=frames();auto ref=simulationReference(120,90,200,200);
    Regions roi{{0,0,5,5},{50,35,20,10},17,1,true};
    for(auto &n:p.nodes)if(n.minTransmission>=.5)n.contrastRatioLower=.001;
    for(std::size_t k=0;k<fs.size();++k){auto pixels=std::make_shared<std::vector<std::uint16_t>>(*fs[k].pixels);
        for(int y=35;y<45;++y)for(int x=50;x<70;++x){const int j=y*120+x;const double t=x<60?.2:.6;
            (*pixels)[j]=static_cast<std::uint16_t>(600+(ref.flat[j]-600)*.75*t+static_cast<double>(k)*2);}
        fs[k].pixels=pixels;}
    const auto m=analyze(fs,ref,roi,p);ASSERT_TRUE(m.measurable)<<m.reason.toStdString();EXPECT_FALSE(m.qualityPassed);EXPECT_LT(m.predictedContrastLower,p.minContrast);EXPECT_GT(m.maxTransmission,.5);
    auto bad=fs;bad.back().context.actualKv=std::numeric_limits<double>::quiet_NaN();EXPECT_FALSE(analyze(bad,ref,roi,p).measurable);
    bad=fs;for(auto &f:bad)f.validBits=14;EXPECT_FALSE(analyze(bad,ref,roi,p).measurable);
    Metrics boundary;boundary.measurable=true;boundary.voltageKv=200;boundary.currentMicroAmp=150;boundary.minTransmission=.49;boundary.minSignal=2000;boundary.maxRaw=30000;
    EXPECT_FALSE(predictAtCurrent(boundary,150,p).qualityPassed); // uncertainty reaches the bad .5+ bin
    p=e.profile();for(std::size_t k=0;k<fs.size();++k){auto pixels=std::make_shared<std::vector<std::uint16_t>>(*fs[k].pixels);
        for(int y=35;y<45;++y)for(int x=50;x<70;++x){const int j=y*120+x;const double t=(x>=54&&x<56&&y>=39&&y<41)?0.:.3;
            (*pixels)[j]=static_cast<std::uint16_t>(600+(ref.flat[j]-600)*.75*t+static_cast<double>(k)*2);}fs[k].pixels=pixels;}
    const auto patch=analyze(fs,ref,roi,p);EXPECT_TRUE(patch.validStatistics);EXPECT_FALSE(patch.qualityPassed);EXPECT_LT(patch.minTransmission,.02); // 2x2 must not disappear inside a 5x5 mean
}
TEST(AeosReview, CompleteSearchMeasuresPointsExcludedByAnInaccurateCurrentExtrapolation) {
    Env e;auto p=e.profile();std::erase_if(p.nodes,[](const auto &n){return n.kv!=200;});p.minCnr=3;
    for(auto &n:p.nodes){n.noiseA=.04;n.maxCurrentMicroAmp=150;}
    Position pos;pos.id="P";auto r=e.request();
    auto measure=[&](double u,double i,const QString &)->std::optional<Metrics>{Metrics m;m.measurable=true;m.voltageKv=u;m.currentMicroAmp=i;m.minTransmission=.3;m.minSignal=2000;m.maxRaw=i==50?40000:45000;
        auto v=predictAtCurrent(m,i,p);v.measured=true;return v;};
    const auto result=search(p,r,{pos},measure,[]{return false;});ASSERT_TRUE(result.recommended)<<result.reason.toStdString();EXPECT_DOUBLE_EQ(result.recommended->currentMicroAmp,75);EXPECT_EQ(result.powerProof,Proof::ExhaustiveOnConfiguredGrid);
    r.search=Search::Quick;const auto quick=search(p,r,{pos},measure,[]{return false;});EXPECT_NE(quick.powerProof,Proof::ExhaustiveOnConfiguredGrid);EXPECT_NE(quick.state,State::NoSolution);
}
TEST(AeosReview, AbsentRuntimeAndReusedDialogAfterPairChange) {
    ct::AutoExposureDialog missing(nullptr);
    missing.refreshFromRuntime();
    EXPECT_TRUE(missing.close());
    Env e;
    ct::AutoExposureDialog dialog(&e.rt);
    auto *profiles=dialog.findChild<QComboBox *>("aeosProfile");
    ASSERT_NE(profiles,nullptr);
    ASSERT_GE(profiles->findData("simulation-aeos"),0);
    ASSERT_TRUE(e.rt.devices().requestSwitchPair(PairId::P600_AREA,true).ok());
    dialog.refreshFromRuntime();
    EXPECT_LT(profiles->findData("simulation-aeos"),0);
    ASSERT_TRUE(e.rt.devices().requestSwitchPair(PairId::P300_AREA,true).ok());
    dialog.refreshFromRuntime();
    EXPECT_GE(profiles->findData("simulation-aeos"),0);
}

TEST(AeosReview, DetectorImagePageRoiAndExposureReference) {
    Env e;
    e.smallGrid();
    auto &det=e.rt.d4343();
    det.setImageFolder(e.temp.path().toStdWString());
    auto &session=e.rt.acquisition().autoExposure();
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    auto original=det.imageSource();
    ASSERT_TRUE(original.pixels);
    session.cancel();
    ASSERT_TRUE(session.waitUntilStopped(std::chrono::seconds(5)));
    ct::DetectorImagePage page(&e.rt);
    page.resize(720,480);
    page.show();
    QApplication::processEvents();
    auto *view=page.findChild<QWidget *>("DetectorRoiView");
    auto *rotation=page.findChild<QComboBox *>("DetectorRotation");
    auto *flip=page.findChild<QCheckBox *>("DetectorFlipX");
    ASSERT_TRUE(view&&rotation&&flip);
    const auto center=view->rect().center();
    QTest::mousePress(view,Qt::LeftButton,{},center-QPoint(35,40));
    QTest::mouseRelease(view,Qt::LeftButton,{},center+QPoint(35,40));
    EXPECT_TRUE(page.findChild<QCheckBox *>("DetectorRoiEnabled")->isChecked());
    auto field=[&](int i){return page.findChild<QSpinBox *>(QString("DetectorRoi%1").arg(i));};
    ASSERT_GT(field(0)->value(),0);
    field(0)->setValue(4);field(1)->setValue(6);
    rotation->setCurrentIndex(1);flip->setChecked(true);
    EXPECT_EQ(field(0)->value(),4);EXPECT_EQ(field(1)->value(),6);
    field(2)->setValue(original.height-8);field(3)->setValue(original.width-12);
    EXPECT_TRUE(det.imageSource().profile.regions.empty());
    ASSERT_TRUE(page.apply());
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    auto ready=session.snapshot();
    ASSERT_TRUE(ready.referenceFrame);
    EXPECT_EQ(ready.referenceFrame->width,original.height-8);
    EXPECT_EQ(ready.referenceFrame->height,original.width-12);
    EXPECT_TRUE(ready.suggestedRegions.has_value());
    session.cancel();ASSERT_TRUE(session.waitUntilStopped(std::chrono::seconds(5)));
    page.reset();ASSERT_TRUE(page.apply());
    EXPECT_TRUE(det.imageSource().profile.resolve(original.width,original.height).identity());
}

TEST(AeosReview, AuditRegressionDetectorImageRoiValidationRoleGuardAndInvalidLabel) {
    Env e;
    e.smallGrid();
    auto &det = e.rt.d4343();
    det.setImageFolder(e.temp.path().toStdWString());
    auto &session = e.rt.acquisition().autoExposure();
    ASSERT_TRUE(session.prepare(e.request()).ok());
    ASSERT_TRUE(settled(session));
    const auto original = det.imageSource();
    ASSERT_TRUE(original.pixels);
    session.cancel();
    ASSERT_TRUE(session.waitUntilStopped(std::chrono::seconds(5)));

    // N8: Out-of-bounds post-rotation ROI rejected by both save() and load()
    const std::wstring badFolder = e.temp.path().toStdWString();
    DetectorImageProfile badProf;
    badProf.turns = 1; // 90 deg swaps rawW/rawH
    const int fullW = original.height;
    const int fullH = original.width;
    badProf.regions[{original.width, original.height}] = {0, 0, fullW + 50, fullH};
    EXPECT_FALSE(badProf.save(badFolder, "bad_roi_key"));

    // Write raw invalid JSON manually at the exact SHA-256 profile path and verify load() rejects it
    const QString hashedName =
        QString::fromLatin1(QCryptographicHash::hash(QByteArray("bad_roi_key"), QCryptographicHash::Sha256).toHex()) +
        QStringLiteral(".json");
    const QString badFilePath = QDir(e.temp.path()).filePath(hashedName);
    QFile rawBad(badFilePath);
    ASSERT_TRUE(rawBad.open(QIODevice::WriteOnly));
    rawBad.write(R"({"version":1,"key":"bad_roi_key","turns":1,"flipX":false,"flipY":false,"regions":[[100,50,0,0,80,100]]})");
    rawBad.close();
    DetectorImageProfile loadedBad;
    EXPECT_FALSE(loadedBad.load(badFolder, "bad_roi_key"));

    // N11: Full-frame orientation map consistency across 0/90/180/270 + flipX/flipY
    for (int turns : {0, 1, 2, 3}) {
        for (bool fx : {false, true}) {
            for (bool fy : {false, true}) {
                DetectorImageProfile p;
                p.turns = turns;
                p.flipX = fx;
                p.flipY = fy;
                const auto map = p.resolve(original.width, original.height);
                const int expW = (turns % 2) ? original.height : original.width;
                const int expH = (turns % 2) ? original.width : original.height;
                EXPECT_EQ(map.w, expW);
                EXPECT_EQ(map.h, expH);
                const auto mapped = map.extract(*original.pixels);
                EXPECT_EQ(mapped.size(), static_cast<std::size_t>(expW) * static_cast<std::size_t>(expH));
            }
        }
    }

    // N6 + N9 + N11: DetectorImagePage enforces role/idle guard and hides invalid label after reset+apply
    ct::DetectorImagePage page(&e.rt);
    auto *invalidLbl = page.findChild<QLabel *>(QStringLiteral("DetectorImageInvalidLabel"));
    ASSERT_NE(invalidLbl, nullptr);
    EXPECT_TRUE(invalidLbl->isHidden());

    // Operator role blocked (mark dirty via reset() so apply() runs full validation)
    e.rt.devices().setActiveUser("op_test", UserRole::Operator, false);
    page.refreshFromRuntime();
    page.reset();
    EXPECT_FALSE(page.apply());
    EXPECT_FALSE(invalidLbl->isHidden());

    // Active acquisition lease blocked even for Engineer
    e.rt.devices().setActiveUser("eng_test", UserRole::MaintenanceEngineer, false);
    page.refreshFromRuntime();
    page.reset();
    DeviceLease busyLease{};
    ASSERT_TRUE(e.rt.devices().acquireLease("busy-img-test", SystemState::Acquiring, false, true, false, &busyLease).ok());
    EXPECT_FALSE(page.apply());
    EXPECT_FALSE(invalidLbl->isHidden());
    e.rt.devices().releaseLease(busyLease.leaseId, SystemState::Idle);

    // Reset + Apply as idle unlocked Engineer succeeds and hides invalid label
    page.refreshFromRuntime();
    page.reset();
    ASSERT_TRUE(page.apply());
    EXPECT_TRUE(invalidLbl->isHidden());
}

TEST(AeosReview, CancelReadyRejectsCompetingOperationsAndAllowsFreshPreparation) {
    Env e;
    e.smallGrid();
    auto &s=e.rt.acquisition().autoExposure();
    EXPECT_FALSE(s.start().ok());
    ASSERT_TRUE(s.prepare(e.request()).ok());
    ASSERT_TRUE(settled(s));
    const auto ready=s.snapshot();
    ASSERT_TRUE(ready.suggestedRegions);
    s.cancel();
    EXPECT_FALSE(s.setRegions(*ready.suggestedRegions).ok());
    EXPECT_FALSE(s.refreshPreparation().ok());
    EXPECT_FALSE(s.start().ok());
    ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));
    EXPECT_EQ(s.snapshot().state,State::Cancelled);
    ASSERT_TRUE(s.prepare(e.request()).ok());
    ASSERT_TRUE(settled(s));
    EXPECT_EQ(s.snapshot().state,State::Ready);
    s.cancel();
    EXPECT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));
}

TEST(AeosReview, ReadyCancellationRacingWithRefreshAlwaysReleasesLease) {
    Env e;
    e.smallGrid();
    auto &s=e.rt.acquisition().autoExposure();
    ASSERT_TRUE(s.prepare(e.request()).ok());
    ASSERT_TRUE(settled(s));
    ASSERT_EQ(s.snapshot().state,State::Ready);
    std::atomic<bool> go{false};
    std::thread refresh([&] {
        while(!go.load()) std::this_thread::yield();
        s.refreshPreparation();
    });
    go=true;
    s.cancel();
    refresh.join();
    ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));
    EXPECT_EQ(s.snapshot().state,State::Cancelled);
    EXPECT_FALSE(e.rt.devices().activeLease());
    EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}

TEST(AeosReview, CancelAtBothReadyPublicationBoundariesReleasesTheLease) {
    for(bool whileWorking:{true,false}){Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();std::atomic<bool> once=false;
        s.setOnChanged([&]{const auto v=s.snapshot();if(v.state==State::Ready&&v.working==whileWorking&&!once.exchange(true))s.cancel(QStringLiteral("准备完成边界取消"));});
        ASSERT_TRUE(s.prepare(e.request()).ok());EXPECT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));s.setOnChanged({});
        EXPECT_TRUE(once.load());EXPECT_EQ(s.snapshot().state,State::Cancelled);EXPECT_FALSE(e.rt.devices().activeLease());EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
    }
}
TEST(AeosReview, MidRunWriteFailureStopsAndDoesNotPoisonTheNextSession) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));
    auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());s.setWriteFailureForTest(true);
    ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::Fault);EXPECT_FALSE(s.snapshot().result.recommended);EXPECT_FALSE(e.rt.devices().activeLease());EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
    s.setWriteFailureForTest(false);ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::Ready)<<s.snapshot().message.toStdString();s.cancel();EXPECT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));
}
TEST(AeosReview, NonStandardExceptionKeepsSnapshotAndStoredReportInFaultState) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));auto roi=*s.snapshot().suggestedRegions;
    roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());std::atomic<bool> once=false;
    s.setOnChanged([&]{if(s.snapshot().state==State::Searching&&!once.exchange(true))throw 42;});
    ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));s.setOnChanged({});const auto v=s.snapshot();EXPECT_EQ(v.state,State::Fault);EXPECT_EQ(v.result.state,State::Fault);EXPECT_FALSE(v.result.recommended);EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());EXPECT_FALSE(e.rt.devices().activeLease());
    QFile report(v.result.reportDirectory+"/auto-exposure.json");ASSERT_TRUE(report.open(QIODevice::ReadOnly));EXPECT_EQ(QJsonDocument::fromJson(report.readAll())["state"].toInt(),static_cast<int>(State::Fault));
}
TEST(AeosReview, PairSwitchBackCannotRevalidateThePreviousRun) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;
    ASSERT_TRUE(s.setRegions(roi).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();const auto id=s.snapshot().positions.front().id;
    ASSERT_TRUE(e.rt.devices().requestSwitchPair(PairId::P600_AREA,false).ok());ASSERT_TRUE(e.rt.devices().requestSwitchPair(PairId::P300_AREA,false).ok());
    ASSERT_TRUE(s.verifyPosition(id,true).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::NeedsRegions);EXPECT_FALSE(s.snapshot().result.recommended);EXPECT_FALSE(s.applyRecommendation(true).ok());
}
TEST(AeosReview, DetectorModeChangedAndRestoredInvalidatesFrozenRoi) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));
    auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());
    const auto before=e.rt.d4343().snapshot();auto config=before.activeConfig;config.rateHz=12;ASSERT_TRUE(e.rt.d4343().configure(config,{}).ok());
    ASSERT_TRUE(e.rt.d4343().configure(before.activeConfig,{}).ok());EXPECT_GT(e.rt.d4343().snapshot().contextRevision,before.contextRevision);
    ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::NeedsRegions);EXPECT_FALSE(s.snapshot().result.recommended);EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}
TEST(AeosReview, ExpiredFinalReviewCannotCarryOldVerifiedFlagsIntoANewCandidate) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();auto r=e.request();r.minVoltageKv=220;r.maxVoltageKv=220;ASSERT_TRUE(s.prepare(r).ok());ASSERT_TRUE(settled(s));
    auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();
    const auto old=s.snapshot().positions.front();ASSERT_TRUE(e.rt.devices().moveAxisAbsolute(AxisId::TR,90,30).ok());
    const auto end=SteadyClock::now()+std::chrono::seconds(5);while(e.rt.motionAdapter().snapshot().axis(AxisId::TR)->moving&&SteadyClock::now()<end)std::this_thread::sleep_for(std::chrono::milliseconds(5));
    r.budget=std::chrono::milliseconds(2500);ASSERT_TRUE(s.prepare(r,true).ok());ASSERT_TRUE(settled(s));roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());
    const auto current=s.snapshot().positions.back().id;std::atomic<bool> delayed=false;
    s.setOnChanged([&]{const auto v=s.snapshot();if(v.state==State::Searching&&v.message==QStringLiteral("已搜索 220 kV")&&!delayed.exchange(true))std::this_thread::sleep_for(std::chrono::milliseconds(2600));});
    ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));s.setOnChanged({});ASSERT_TRUE(delayed.load());ASSERT_EQ(s.snapshot().state,State::NeedsReview)<<s.snapshot().message.toStdString();
    EXPECT_FALSE(s.snapshot().positions.front().verified);ASSERT_TRUE(s.verifyPosition(current,true).ok());ASSERT_TRUE(settled(s));
    EXPECT_EQ(s.snapshot().state,State::NeedsReview);EXPECT_FALSE(s.snapshot().positions.front().verified);EXPECT_FALSE(s.applyRecommendation(true).ok());
    EXPECT_EQ(s.snapshot().positions.front().regions.version,old.regions.version);
}
TEST(Aeos, JointSearchMatchesExhaustiveReferenceAndSeparatesMinimumVoltage) {
    Env e;auto p=e.profile();std::erase_if(p.nodes,[](const auto &n){return n.kv!=160&&n.kv!=200;});
    for(auto &n:p.nodes){n.noiseA=n.kv==160?.04:.008;n.maxCurrentMicroAmp=200;}
    Request r=e.request();r.initialVoltageKv=180;Position pos;pos.id="P";std::vector<Position> positions{pos};
    auto measure=[&](double u,double i,const QString &)->std::optional<Metrics>{Metrics m;m.measurable=true;m.voltageKv=u;m.currentMicroAmp=50;m.minTransmission=.3;m.minSignal=2000;m.maxRaw=5000;auto v=predictAtCurrent(m,i,p);v.measured=true;return v;};
    double minPower=1e9,minVoltage=1e9;for(double u:voltageOrder(p,r))for(double i:legalCurrents(p,u)){const auto m=*measure(u,i,{});if(m.qualityPassed){minPower=std::min(minPower,u*i/1000);minVoltage=std::min(minVoltage,u);}}
    const auto result=search(p,r,positions,measure,[]{return false;});ASSERT_TRUE(result.recommended);ASSERT_TRUE(result.minimumVoltage);
    EXPECT_DOUBLE_EQ(result.recommended->powerW,minPower);EXPECT_DOUBLE_EQ(result.minimumVoltage->voltageKv,minVoltage);EXPECT_NE(result.recommended->voltageKv,result.minimumVoltage->voltageKv);
    EXPECT_EQ(result.powerProof,Proof::ExhaustiveOnConfiguredGrid);
    r.mode=Mode::Automatic;const auto automatic=search(p,r,positions,measure,[]{return false;});EXPECT_EQ(automatic.recommended->powerW,result.recommended->powerW);
    const auto cancelled=search(p,r,positions,measure,[]{return true;});EXPECT_EQ(cancelled.state,State::Cancelled);
    const auto unknown=search(p,r,positions,[](double,double,const QString &)->std::optional<Metrics>{return {};},[]{return false;});EXPECT_EQ(unknown.state,State::Indeterminate);EXPECT_FALSE(unknown.recommended);
}
TEST(Aeos, BudgetAndUncoveredModelsNeverClaimAnExhaustiveSolution) {
    Env e;auto p=e.profile();auto r=e.request();r.budget=std::chrono::milliseconds(1);Position pos;pos.id="P";
    auto measure=[&](double u,double i,const QString &)->std::optional<Metrics>{std::this_thread::sleep_for(std::chrono::milliseconds(3));Metrics m;m.measurable=true;m.voltageKv=u;m.currentMicroAmp=i;m.minTransmission=.3;m.minSignal=2000;m.maxRaw=5000;auto v=predictAtCurrent(m,i,p);v.measured=true;return v;};
    const auto result=search(p,r,{pos},measure,[]{return false;});EXPECT_NE(result.powerProof,Proof::ExhaustiveOnConfiguredGrid);EXPECT_NE(result.state,State::NoSolution);
    r.budget=std::chrono::seconds(1);for(auto &n:p.nodes){n.minTransmission=.5;n.maxTransmission=.6;}p.nodes.resize(1);
    const auto uncovered=search(p,r,{pos},measure,[]{return false;});EXPECT_EQ(uncovered.state,State::Indeterminate);EXPECT_FALSE(uncovered.recommended);
}
TEST(Aeos, UnknownEncoderIsNotReportedAsZeroAndRequiresAnApprovedStaticProfile) {
    Env e(false);e.smallGrid();auto config=e.rt.motionAdapter().axisConfig(AxisId::TR);config.configured=false;ASSERT_TRUE(e.rt.motionAdapter().setAxisConfig(config).ok());
    auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));const auto v=s.snapshot();ASSERT_EQ(v.state,State::Ready)<<v.message.toStdString();ASSERT_FALSE(v.positions.empty());EXPECT_FALSE(v.positions[0].actualAngleDeg);EXPECT_FALSE(v.referenceFrame->association.actualAngleDeg);
    s.cancel();ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));auto p=e.profile();p.certifiedStationaryWithoutEncoder=false;ASSERT_TRUE(e.rt.catalog().setAutoExposureProfile(p).ok());ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::Unavailable);EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}
TEST(Aeos, ProfilesReferencesAndSemanticInvalidation) {
    Env e;auto p=e.profile();QString error;const auto path=e.temp.path()+"/profile.json";ASSERT_TRUE(saveProfile(path,p,&error));Profile loaded;ASSERT_TRUE(loadProfile(path,&loaded,&error));
    EXPECT_EQ(loaded.digest,profileDigest(loaded));
    const auto ref=simulationReference(20,20,200,200);const auto refPath=e.temp.path()+"/ref.aeosref";ASSERT_TRUE(saveReference(refPath,ref,&error));QFile f(refPath);ASSERT_TRUE(f.open(QIODevice::ReadOnly));const auto bytes=f.readAll();f.close();const auto sha=QString::fromLatin1(QCryptographicHash::hash(bytes,QCryptographicHash::Sha256).toHex());Reference read;
    ASSERT_TRUE(loadReference(refPath,200,sha,&read,&error));EXPECT_EQ(read.dark,ref.dark);EXPECT_FALSE(loadReference(refPath,200,QString(64,'0'),&read,&error));
    ASSERT_TRUE(f.open(QIODevice::WriteOnly));f.write(bytes.left(bytes.size()-1));f.close();EXPECT_FALSE(loadReference(refPath,200,sha,&read,&error));
    const auto digest=p.digest;p.minSnr+=1;ASSERT_TRUE(e.rt.catalog().setAutoExposureProfile(p).ok());EXPECT_NE(e.profile().digest,digest);
    QFile json(path);ASSERT_TRUE(json.open(QIODevice::ReadOnly));auto o=QJsonDocument::fromJson(json.readAll()).object();json.close();o["schemaVersion"]=999;ASSERT_TRUE(json.open(QIODevice::WriteOnly));json.write(QJsonDocument(o).toJson());json.close();const auto original=loaded.id;EXPECT_FALSE(loadProfile(path,&loaded,&error));EXPECT_EQ(loaded.id,original);
}
TEST(Aeos, CalibrationBuilderRequiresIndependentValidationAndRejectsEscapedReferences) {
    Env e;auto p=e.profile();p.nodes.resize(1);p.nodes[0].maxCurrentMicroAmp=200;const auto manifest=e.temp.path()+"/manifest.json",output=e.temp.path()+"/built.json";QString err;
    auto object=profileDocument(p);QJsonArray fit,validation;
    auto record=[](double i){return QJsonObject{{"currentMicroAmp",i},{"ctNoiseStd",std::sqrt(.02/i+.04/(i*i)+1e-6)},{"meanAttenuation",1.0},{"contrastDelta",.08},{"contrastRatio",.08},{"resolutionUm",65.0},{"focalSpotUm",50.0}};};
    for(double i:{50.,100.,200.})fit.append(record(i));for(double i:{75.,150.})validation.append(record(i));
    object["calibrationGroups"]=QJsonArray{QJsonObject{{"fit",fit},{"validation",validation}}};
    auto write=[&]{QFile file(manifest);EXPECT_TRUE(file.open(QIODevice::WriteOnly));file.write(QJsonDocument(object).toJson());};write();
    ASSERT_TRUE(buildProfile(manifest,output,&err))<<err.toStdString();Profile built;ASSERT_TRUE(loadProfile(output,&built,&err));EXPECT_NEAR(built.nodes[0].noiseA,.02,1e-8);
    auto wide=object["nodes"].toArray();auto untested=wide[0].toObject();untested["maxCurrentMicroAmp"]=800;wide[0]=untested;const auto original=object["nodes"];object["nodes"]=wide;write();EXPECT_FALSE(buildProfile(manifest,output,&err));object["nodes"]=original;
    validation[0]=record(50);object["calibrationGroups"]=QJsonArray{QJsonObject{{"fit",fit},{"validation",validation}}};write();EXPECT_FALSE(buildProfile(manifest,output,&err));
    object["simulationOnly"]=false;auto nodes=object["nodes"].toArray();auto n=nodes[0].toObject();n["referenceFile"]="../outside.aeosref";n["referenceSha256"]=QString(64,'a');nodes[0]=n;object["nodes"]=nodes;write();EXPECT_FALSE(loadProfile(manifest,&built,&err));
}
TEST(Aeos, SemiAutomaticRoundTripUsesLeasePersistsEvidenceAndNeverRotates) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();const auto angle=e.rt.motionAdapter().snapshot().axis(AxisId::TR)->position;
    ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));auto v=s.snapshot();ASSERT_EQ(v.state,State::Ready)<<v.message.toStdString();ASSERT_TRUE(v.suggestedRegions);EXPECT_FALSE(s.start().ok());
    auto roi=*v.suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s,60000));v=s.snapshot();
    ASSERT_EQ(v.state,State::Completed)<<v.message.toStdString();ASSERT_TRUE(v.result.recommended);EXPECT_TRUE(v.result.recommended->verified);EXPECT_TRUE(v.result.minimumVoltage);
    EXPECT_DOUBLE_EQ(e.rt.motionAdapter().snapshot().axis(AxisId::TR)->position,angle);EXPECT_FALSE(e.rt.devices().activeLease());EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());EXPECT_FALSE(e.rt.d4343().snapshot().acquiring);
    const auto dir=v.result.reportDirectory;QFile report(dir+"/auto-exposure.json");ASSERT_TRUE(report.open(QIODevice::ReadOnly));const auto o=QJsonDocument::fromJson(report.readAll()).object();EXPECT_GT(o["measurements"].toArray().size(),0);EXPECT_FALSE(o["recommended"].toObject().isEmpty());
    QFile manifest(dir+"/manifest.json");ASSERT_TRUE(manifest.open(QIODevice::ReadOnly));EXPECT_TRUE(manifest.readAll().contains("Completed"));
    ASSERT_TRUE(s.applyRecommendation(true).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
    ct::ScanRecipePanel panel(&e.rt);auto profile=e.profile();profile.rateHz=12;profile.averageFrames=3;
    panel.setExposureParameters(profile,*v.result.recommended);const auto recipe=panel.buildRecipeFromUi();
    EXPECT_EQ(recipe.kind,ScanKind::AreaStepCT);EXPECT_EQ(recipe.projectionCount,profile.projectionCount);EXPECT_EQ(recipe.framesPerProjection,3);EXPECT_DOUBLE_EQ(recipe.rateHz,12);
    panel.findChildren<QSpinBox *>().front()->setValue(profile.projectionCount+1);EXPECT_NE(panel.buildRecipeFromUi().rateHz,12);
    panel.setExposureParameters(profile,*v.result.recommended);
    e.rt.auth().logout();panel.refreshFromRuntime();
    EXPECT_TRUE(e.rt.acquisition().isApprovedRecipeExactMatch(panel.buildRecipeFromUi()));
    ASSERT_TRUE(e.rt.auth().authenticate("engineer","engineer").ok);panel.refreshFromRuntime();
    EXPECT_NE(panel.buildRecipeFromUi().rateHz,12);
}
TEST(Aeos, CancelPreparationAndWriteFailureSafelyStop) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Ready)<<s.snapshot().message.toStdString();
    s.cancel();ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));EXPECT_EQ(s.snapshot().state,State::Cancelled);EXPECT_FALSE(e.rt.devices().activeLease());EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
    s.setWriteFailureForTest(true);ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::Fault);EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());EXPECT_FALSE(e.rt.devices().activeLease());
}
TEST(Aeos, AutoSamplesActualAnglesAndReverifiesFullCoverage) {
    Env e;e.smallGrid();auto r=e.request();r.mode=Mode::Automatic;r.budget=std::chrono::seconds(120);auto &s=e.rt.acquisition().autoExposure();
    ASSERT_TRUE(s.prepare(r).ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Ready)<<s.snapshot().message.toStdString();ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s,120000));
    const auto v=s.snapshot();ASSERT_EQ(v.state,State::Completed)<<v.message.toStdString();EXPECT_EQ(v.positions.size(),4);ASSERT_TRUE(v.result.recommended);EXPECT_EQ(v.result.recommended->verifiedPositions.size(),4);
    EXPECT_TRUE(std::any_of(v.result.measurements.begin(),v.result.measurements.end(),[](const auto &m){return m.purpose=="pilot";}));
    EXPECT_TRUE(std::any_of(v.result.measurements.begin(),v.result.measurements.end(),[](const auto &m){return m.purpose=="verification";}));
    for(const auto &p:v.positions){EXPECT_TRUE(p.actualAngleDeg);EXPECT_FALSE(p.userDeclared);EXPECT_TRUE(p.verified);}EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}
TEST(Aeos, ChangedGeometryAndProfileInvalidateEvidenceWithoutMotion) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));auto v=s.snapshot();ASSERT_EQ(v.state,State::Ready)<<v.message.toStdString();
    auto roi=*v.suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());
    auto p=e.profile();p.minSnr+=.1;ASSERT_TRUE(e.rt.catalog().setAutoExposureProfile(p).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::NeedsRegions);EXPECT_FALSE(e.rt.devices().activeLease());
    ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));v=s.snapshot();roi=*v.suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();
    const auto pp=e.rt.catalog().pairProfile(PairId::P300_AREA);auto g=*e.rt.catalog().geometry(pp.pair,pp.geometryVersion);g.sodMm+=1;e.rt.catalog().upsertGeometry(g);
    ASSERT_TRUE(s.applyRecommendation(true).ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().state,State::NeedsRegions);EXPECT_TRUE(e.rt.s300().snapshot().confirmedXRayOff());
}
TEST(Aeos, AddedManualPositionRetainsItsOwnRegionsAndRequiresNewEvidence) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();const auto r=e.request();ASSERT_TRUE(s.prepare(r).ok());ASSERT_TRUE(settled(s));auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());ASSERT_TRUE(s.start().ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();
    const auto old=s.snapshot().positions.front();ASSERT_TRUE(e.rt.devices().moveAxisAbsolute(AxisId::TR,90,30).ok());
    const auto until=SteadyClock::now()+std::chrono::seconds(5);while(e.rt.motionAdapter().snapshot().axis(AxisId::TR)->moving&&SteadyClock::now()<until)std::this_thread::sleep_for(std::chrono::milliseconds(5));
    ASSERT_TRUE(s.prepare(r,true).ok());ASSERT_TRUE(settled(s));auto v=s.snapshot();ASSERT_EQ(v.state,State::Ready)<<v.message.toStdString();ASSERT_EQ(v.positions.size(),2);EXPECT_EQ(v.positions.front().regions.object,old.regions.object);EXPECT_NE(v.positions.back().regions.frameEpoch,old.regions.frameEpoch);EXPECT_FALSE(v.positions.back().regions.userConfirmedStationary);EXPECT_FALSE(v.result.recommended);EXPECT_FALSE(v.positions.front().verified);
    ASSERT_TRUE(s.refreshPreparation().ok());ASSERT_TRUE(settled(s));EXPECT_EQ(s.snapshot().positions.size(),2);s.cancel();ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));
}
TEST(Aeos, ActiveCancellationInterlockAndUnconfirmedOffCannotReturnSuccess) {
    for(int fault=0;fault<3;++fault){Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));auto roi=*s.snapshot().suggestedRegions;roi.userConfirmedStationary=true;ASSERT_TRUE(s.setRegions(roi).ok());
        ASSERT_TRUE(s.start().ok());if(fault==0)s.cancel();else if(fault==1)e.rt.safetyAdapter().setEmergencyStopReleased(false);else e.rt.s300().injectUnconfirmedXRayOff(true);
        ASSERT_TRUE(settled(s));EXPECT_NE(s.snapshot().state,State::Completed);EXPECT_FALSE(e.rt.devices().activeLease());if(fault==2)EXPECT_EQ(e.rt.devices().systemState(),SystemState::FaultLocked);
        if(fault==2)e.rt.s300().injectUnconfirmedXRayOff(false);
    }
}
TEST(Aeos, RuntimeDialogUsesImageCoordinatesAndCapturesRealWidgets) {
    Env e;e.smallGrid();auto &s=e.rt.acquisition().autoExposure();ASSERT_TRUE(s.prepare(e.request()).ok());ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Ready)<<s.snapshot().message.toStdString();
    ct::AutoExposureDialog dialog(&e.rt);dialog.resize(1100,800);dialog.show();ASSERT_TRUE(QTest::qWaitForWindowExposed(&dialog));dialog.refreshFromRuntime();
    auto *canvas=dynamic_cast<ct::ImageCanvas *>(dialog.findChild<QWidget *>("aeosCanvas"));ASSERT_TRUE(canvas);ASSERT_TRUE(canvas->hasImage());const auto v=s.snapshot();ASSERT_TRUE(v.suggestedRegions);
    const auto raw=canvas->rawSourceImage();canvas->autoWindowLevelMinMax();canvas->setPan(QPointF(10,-10));EXPECT_EQ(canvas->rawSourceImage(),raw);
    auto select=[&](const char *button,Rect r){
        dialog.findChild<QPushButton *>(button)->click();const auto target=canvas->imageRect();const auto size=canvas->imageSize();
        auto map=[&](double x,double y){return QPoint(qRound(target.x()+x*target.width()/size.width()),qRound(target.y()+y*target.height()/size.height()));};
        QTest::mousePress(canvas,Qt::LeftButton,Qt::NoModifier,map(r.x,r.y));QTest::mouseMove(canvas,map(r.x+r.width,r.y+r.height));QTest::mouseRelease(canvas,Qt::LeftButton,Qt::NoModifier,map(r.x+r.width,r.y+r.height));
    };
    select("aeosAir",v.suggestedRegions->air);select("aeosObject",v.suggestedRegions->object);
    dialog.findChild<QCheckBox *>("aeosStationary")->setChecked(true);dialog.findChild<QPushButton *>("aeosCommitRegions")->click();
    ASSERT_TRUE(dialog.findChild<QPushButton *>("aeosStart")->isEnabled());const auto selected=s.snapshot().positions.back().regions;
    EXPECT_NEAR(selected.air.x,v.suggestedRegions->air.x,1);EXPECT_NEAR(selected.object.y,v.suggestedRegions->object.y,1);
    const auto path=QDir::currentPath()+"/out/acceptance/aeos";QDir().mkpath(path);
    for(int mode:{2,1}){ct::theme::applyAppearance(mode);QApplication::processEvents();QTest::qWait(60);ASSERT_TRUE(dialog.grab().save(path+(mode==2?"/dark.png":"/light.png")));}
    dialog.resize(850,650);QApplication::processEvents();ASSERT_TRUE(dialog.grab().save(path+"/compact.png"));
    const int scale=ct::AppSettings::instance().fontScale();ct::AppSettings::instance().setFontScale(150);ct::theme::refreshAppearance();QApplication::processEvents();QTest::qWait(60);ASSERT_TRUE(dialog.grab().save(path+"/font150.png"));
    EXPECT_EQ(dialog.findChild<QScrollArea *>()->horizontalScrollBar()->maximum(),0);
    ct::AppSettings::instance().setFontScale(scale);ct::theme::refreshAppearance();
    dialog.findChild<QPushButton *>("aeosStart")->click();ASSERT_TRUE(settled(s));ASSERT_EQ(s.snapshot().state,State::Completed)<<s.snapshot().message.toStdString();dialog.refreshFromRuntime();
    dialog.resize(1100,800);auto *tabs=dialog.findChild<QTabWidget *>();ASSERT_TRUE(tabs);tabs->setCurrentIndex(1);QApplication::processEvents();QTest::qWait(60);ASSERT_TRUE(dialog.grab().save(path+"/result-light.png"));
    ct::theme::applyAppearance(2);QApplication::processEvents();QTest::qWait(60);ASSERT_TRUE(dialog.grab().save(path+"/result-dark.png"));
    tabs->setCurrentIndex(2);QApplication::processEvents();ASSERT_TRUE(dialog.grab().save(path+"/report.png"));
    bool synced=false;dialog.onParametersApplied=[&](const Profile &,const Candidate &){synced=true;};
    dialog.findChildren<QCheckBox *>().back()->setChecked(true);dialog.findChild<QPushButton *>("aeosApply")->click();ASSERT_TRUE(settled(s));
    auto changed=e.profile();changed.minSnr+=.1;ASSERT_TRUE(e.rt.catalog().setAutoExposureProfile(changed).ok());dialog.refreshFromRuntime();
    EXPECT_FALSE(synced);EXPECT_FALSE(dialog.findChild<QPushButton *>("aeosApply")->isEnabled());
    s.cancel();ASSERT_TRUE(s.waitUntilStopped(std::chrono::seconds(5)));dialog.close();
}
}
int main(int argc,char **argv){QApplication app(argc,argv);QStandardPaths::setTestModeEnabled(true);ct::theme::apply(app);::testing::InitGoogleTest(&argc,argv);return RUN_ALL_TESTS();}
