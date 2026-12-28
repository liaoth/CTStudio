#include "CtAcquisitionTestHarness.h"
#include "modules/StationReceiver.h"
#include "modules/StationRecipeSync.h"
#include "ui/dialogs/WorkstationSettingsPage.h"
#include <QComboBox>
#include <QDialogButtonBox>
#include <QLineEdit>
#include <QPushButton>
#include "acquisition/StationRecipeStore.h"
#include "processing/recon/ReconProjectionSource.h"
#include <QJsonArray>
#include <cmath>
#include <future>
#include <QScopeGuard>
#include <QProcess>
namespace {
using namespace ct::acq;
using namespace ct_acq_test;
using namespace ct::station;
using namespace ct::recon;


QJsonObject profiles(const ScanRecipe &r) {
    return {{QString::fromLatin1(toString(r.pair))+"/"+QString::number(r.detectorModeId),
             QJsonObject{{"version","test-scale"},{"effectiveAirI0",42000.0},{"positiveTr","CW"},
                         {"szToObjectZSign",1},{"volumeMm",QJsonArray{-1,1,-1,1,-0.1,0.1}}}}};
}

TEST(CtStation, DeploymentIsVersionedAndDoesNotReplaceDamagedSettings) {
    using namespace ct;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto file=dir.filePath("workstation.json");
    WorkstationSettings loaded;
    ASSERT_TRUE(loadDeployment(file,loaded));
    EXPECT_EQ(loaded.mode,WorkstationMode::Single);
    EXPECT_FALSE(loaded.retainsCache());
    WorkstationSettings s;
    s.mode=WorkstationMode::Acquisition;
    s.progressRoot="relative";
    EXPECT_FALSE(saveDeployment(file,s));
    s.progressRoot="//RECON/Status";
    ASSERT_TRUE(saveDeployment(file,s));
    ASSERT_TRUE(loadDeployment(file,loaded));
    EXPECT_TRUE(loaded.retainsCache());
    EXPECT_FALSE(loaded.receives());
    EXPECT_NE(layoutId(loaded.mode),layoutId(WorkstationMode::Single));
    s.mode=WorkstationMode::Reconstruction;
    s.receiverConfig=dir.filePath("receiver.json");
    ASSERT_TRUE(saveDeployment(file,s));
    ASSERT_TRUE(loadDeployment(file,loaded));
    EXPECT_TRUE(loaded.receives());
    EXPECT_NE(layoutId(loaded.mode),layoutId(WorkstationMode::Acquisition));
    ASSERT_TRUE(saveJson(file,{{"schemaVersion",99}}));
    EXPECT_FALSE(loadDeployment(file,loaded));
    EXPECT_EQ(loaded.mode,WorkstationMode::Reconstruction);
    EXPECT_FALSE(saveDeployment(file,{}));
    EXPECT_EQ(readJsonFile(std::filesystem::path(file.toStdWString()))["schemaVersion"].toInt(),99);
}

TEST(CtStation, OfflineModesDoNotRequireNetworkOrReceiverFiles) {
    using namespace ct;
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const auto file=dir.filePath("workstation.json");
    WorkstationSettings initial;
    initial.progressRoot="//unused/archive";
    initial.localConfig=dir.filePath("single.json");
    ui::WorkstationSettingsPage page(initial,nullptr);
    auto *mode=page.findChild<QComboBox *>("stationMode");
    auto *path=page.findChild<QLineEdit *>("stationPath");
    auto *buttons=page.findChild<QDialogButtonBox *>();
    ASSERT_TRUE(mode && path && buttons);
    auto *save=buttons->button(QDialogButtonBox::Save);
    for (const auto role:{WorkstationMode::Reconstruction,WorkstationMode::Acquisition}) {
        mode->setCurrentIndex(int(role));
        path->setText("relative");
        EXPECT_FALSE(save->isEnabled());
        path->clear();
        ASSERT_TRUE(save->isEnabled());
        ASSERT_TRUE(saveDeployment(file,page.selection()));
        WorkstationSettings loaded;
        ASSERT_TRUE(loadDeployment(file,loaded));
        EXPECT_EQ(loaded.mode,role);
        EXPECT_FALSE(loaded.receives());
        EXPECT_FALSE(loaded.tracksProgress());
        EXPECT_EQ(loaded.retainsCache(),role==WorkstationMode::Acquisition);
        EXPECT_TRUE(desktopConfig(loaded,dir.path()).isEmpty());
    }
    mode->setCurrentIndex(int(WorkstationMode::Reconstruction));
    path->setText("//server/receiver.json");
    EXPECT_FALSE(save->isEnabled());
    path->setText(dir.filePath("receiver.json"));
    EXPECT_TRUE(page.selection().receives());
    path->clear();
    save->click();
    EXPECT_EQ(page.result(),QDialog::Accepted);
    EXPECT_FALSE(page.selection().receives());
    EXPECT_EQ(page.selection().localConfig,initial.localConfig);
}

TEST(CtStation, DesktopReceiverStopsWithoutMarkerAndPublishesOnlyProgress) {
    using namespace ct;
    QTemporaryDir dir;
    const auto archive=dir.filePath("archive");
    const auto local=dir.filePath("captures");
    ASSERT_TRUE(QDir().mkpath(local));
    WorkstationSettings s;
    s.localConfig=dir.filePath("config.json");
    ASSERT_TRUE(saveJson(s.localConfig,{{"schemaVersion",1},{"source","//ACQ/ignored"},
                                        {"archive",archive},{"once",true}}));
    const auto cfg=desktopConfig(s,local);
    EXPECT_EQ(cfg["source"].toString(),local);
    EXPECT_FALSE(cfg["once"].toBool());
    EXPECT_TRUE(desktopConfig(s,archive).isEmpty());
    EXPECT_TRUE(desktopConfig(s,"//ACQ/remote").isEmpty());
    std::atomic_bool cancel{false};
    auto process=std::async(std::launch::async,runDesktopReceiver,s,local,std::ref(cancel),nullptr);
    auto guard=qScopeGuard([&]{cancel=true;});
    QJsonObject state;
    for (int i=0;i<120;++i) {
        state=readProgress(archive);
        if (state["online"].toBool()) break;
        QThread::msleep(50);
    }
    EXPECT_TRUE(state["online"].toBool());
    EXPECT_TRUE(state["sourceAvailable"].toBool());
    EXPECT_FALSE(QJsonDocument(state).toJson().contains(local.toUtf8()));
    cancel=true;
    EXPECT_EQ(process.get(),0);
    EXPECT_FALSE(readProgress(archive)["online"].toBool(true));
    EXPECT_FALSE(QFileInfo::exists(archive+"/stop.request"));
}

TEST(CtStation, RecipeFeedbackIsFrozenIdempotentAndScoped) {
    QTemporaryDir project,local,remote;
    ASSERT_TRUE(project.isValid() && local.isValid() && remote.isValid());
    const QJsonObject recipe{{"recipeId","bracket-1"},{"pair","P300_AREA"},
                             {"detectorModeId",1},{"scanPattern","StandardCircular"}};
    const auto first=bindStationRecipe(project.path(),"run-100-1",recipe);
    const auto parallel=bindStationRecipe(project.path(),"run-101-1",recipe);
    ASSERT_FALSE(first.isEmpty());
    auto params=first["params"].toObject();
    EXPECT_FALSE(params["ring"].toBool());
    params["filter"]=2;
    params["ring"]=true;
    params["strength"]=0.65;
    params["quadratic"]=0.035;
    auto patch=createPatch(first,params);
    ASSERT_FALSE(patch.isEmpty());
    auto forbidden=patch;
    auto changed=patch["changedParams"].toObject();
    changed["roi"]=QJsonArray{1,2,3,4};
    forbidden["changedParams"]=changed;
    EXPECT_FALSE(publishPatch(remote.path(),forbidden));
    ASSERT_TRUE(publishPatch(remote.path(),patch));
    EXPECT_TRUE(publishPatch(remote.path(),createPatch(first,params)));
    EXPECT_EQ(readAcknowledgement(remote.path(),local.path(),"run-100-1"),"Pending");
    EXPECT_TRUE(pullPatches(remote.path(),local.path(),project.path()));
    EXPECT_EQ(readAcknowledgement(remote.path(),local.path(),"run-100-1"),"Applied");
    ASSERT_TRUE(QFile::remove(local.filePath(".station-ack/run-100-1.json")));
    EXPECT_TRUE(pullPatches(remote.path(),local.path(),project.path()));
    EXPECT_EQ(readAcknowledgement(remote.path(),local.path(),"run-100-1"),"Applied");
    EXPECT_FALSE(parallel["params"].toObject()["ring"].toBool());
    auto other=params;
    other["filter"]=1;
    EXPECT_FALSE(publishPatch(remote.path(),createPatch(first,other)));
    ASSERT_TRUE(publishPatch(remote.path(),createPatch(parallel,other)));
    EXPECT_TRUE(pullPatches(remote.path(),local.path(),project.path()));
    EXPECT_EQ(readAcknowledgement(remote.path(),local.path(),"run-101-1"),"Conflict");
    const auto next=bindStationRecipe(project.path(),"run-102-1",recipe);
    EXPECT_EQ(next["baseReconRecipeVersion"].toInt(),1);
    EXPECT_EQ(next["params"].toObject(),params);
    auto alternate=recipe;
    alternate["scanPattern"]="Helical";
    const auto helical=bindStationRecipe(project.path(),"run-103-1",alternate);
    EXPECT_EQ(helical["baseReconRecipeVersion"].toInt(),0);
    EXPECT_FALSE(helical["params"].toObject()["ring"].toBool());
    auto invalid=helical;
    invalid["params"]=params;
    EXPECT_EQ(acceptStationRecipe(project.path(),invalid),RecipeReceipt::Rejected);
}

TEST(CtStation, RecoverSplitProjectionAndCheckStreamAgainstOffline) {
    TestEnv env;
    env.homeRequiredAxes();
    auto &dm=env.rt->devices();
    ScanRecipe r;
    r.kind=ScanKind::AreaStepCT;
    r.scanPattern=CtScanPattern::TxOffset;
    r.trajectory.txOffsetMm=dm.motion()->snapshot().axis(AxisId::TX)->position-AreaTrajectory::txCenterMm;
    r.projectionCount=5;
    r.rotationDirection=-1;
    r.framesPerProjection=2;
    r.areaRoi={true,3,2,32,30};
    r.settleTimeMs=0;
    QTemporaryDir local, remote;
    CaptureOptions output{local.path(),"tif","tif"};
    output.retainStepCache=true;
    auto &service=env.rt->acquisition();
    auto start=service.startSavedRun(r,output);
    ASSERT_TRUE(start.ok())<<start.error.message;
    const auto completed=service.waitForCurrentRun();
    ASSERT_EQ(completed.state,RunState::Completed)<<completed.terminationReason;
    const QDir dir(QString::fromStdWString(completed.runDirectory.wstring()));
    const auto stages=dir.entryList({".capture-*"},QDir::Dirs|QDir::Hidden);
    ASSERT_EQ(stages.size(),1);
    const auto src=dir.filePath(stages[0]+"/runs/"+QString::fromStdString(completed.runId));
    const auto manifest=src+"/manifest.json";
    const auto original=readJsonFile(std::filesystem::path(manifest.toStdWString()));
    auto partial=original;
    auto chunks=original["committedChunks"].toArray();
    ASSERT_EQ(chunks.size(),10);
    while (chunks.size()>3) chunks.removeLast();
    partial.insert("committedChunks",chunks);
    partial.insert("state","Running");
    ASSERT_TRUE(saveJson(manifest,partial));
    QString dest,error;
    CommittedStreamProjectionSource live;
    ProjectionSourceWatermark mark;
    {
        ProjectionArchive a;
        const auto first=a.advance(src,remote.path(),profiles(r));
        ASSERT_TRUE(first.error.isEmpty())<<first.error.toStdString();
        EXPECT_EQ(first.committed,1);
        EXPECT_FALSE(first.sealed);
        dest=first.directory;
        ASSERT_TRUE(live.open(dest,&error))<<error.toStdString();
        ASSERT_TRUE(live.refresh(&mark,&error))<<error.toStdString();
        EXPECT_EQ(mark.committedContiguousCount,1);
        EXPECT_FALSE(live.verifyFinalManifestIntegrity().publishable);
        QFile log(dest+"/projections.committed.jsonl");
        ASSERT_TRUE(log.open(QIODevice::Append));
        ASSERT_EQ(log.write("{"),1);
    }
    ASSERT_TRUE(saveJson(manifest,original));
    {
        ProjectionArchive restarted;
        const auto last=restarted.advance(src,remote.path(),profiles(r));
        ASSERT_TRUE(last.error.isEmpty())<<last.error.toStdString();
        ASSERT_TRUE(last.complete && last.sealed);
        EXPECT_EQ(last.committed,5);
        EXPECT_TRUE(last.calibrated);
    }
    ASSERT_TRUE(live.refresh(&mark,&error))<<error.toStdString();
    EXPECT_EQ(mark.committedContiguousCount,5);
    EXPECT_TRUE(live.verifyFinalManifestIntegrity().publishable);
    OfflineDatasetProjectionSource offline;
    ASSERT_TRUE(offline.open(dest,&error))<<error.toStdString();
    EXPECT_FALSE(offline.isLegacyOfflineOnly());
    EXPECT_TRUE(offline.verifyFinalManifestIntegrity().ok);
    std::vector<float> a,b;
    ASSERT_TRUE(live.loadProjectionPixels(2,&a,&error))<<error.toStdString();
    ASSERT_TRUE(offline.loadProjectionPixels(2,&b,&error))<<error.toStdString();
    EXPECT_EQ(a,b);
    EXPECT_EQ(a.size(),32*30);
    CommittedProjectionRecord record;
    ASSERT_TRUE(live.readProjectionRecord(5,&record,&error));
    EXPECT_NEAR(record.cumulativeAngleDeg,-288,1e-4);
    EXPECT_EQ(record.sourceFrameFirst,9);
    EXPECT_EQ(record.sourceFrameLast,10);
    EXPECT_EQ(QDir(dest+"/Frames").entryList({"*.tif"},QDir::Files).size(),10);
    const auto config=remote.path()+"/config.json";
    ASSERT_TRUE(saveJson(config,{{"schemaVersion",1},{"source",local.path()},{"archive",remote.path()},
                                 {"profiles",profiles(r)},{"once",true}}));
    EXPECT_EQ(receive(config),0);
    const auto rows=readProgress(remote.path())["jobs"].toArray();
    ASSERT_EQ(rows.size(),1);
    EXPECT_EQ(rows.first().toObject()["committed"].toInt(),5);
    EXPECT_EQ(rows.first().toObject()["planned"].toInt(),5);
    EXPECT_TRUE(rows.first().toObject()["complete"].toBool());
    if (qEnvironmentVariableIsSet("CT_BRIDGE_PROCESS")) {
        QProcess process;
        process.start(qEnvironmentVariable("CT_BRIDGE_PROCESS"),{"--ct-receive",config});
        ASSERT_TRUE(process.waitForFinished(30000))<<process.errorString().toStdString();
        EXPECT_EQ(process.exitStatus(),QProcess::NormalExit);
        EXPECT_EQ(process.exitCode(),0)<<process.readAllStandardError().toStdString();
    }
    QTemporaryDir pending;
    ASSERT_TRUE(pending.isValid());
    ProjectionArchive uncalibrated;
    const auto raw=uncalibrated.advance(src,pending.path(),{});
    ASSERT_TRUE(raw.complete && !raw.calibrated)<<raw.error.toStdString();
    CommittedStreamProjectionSource noScale;
    ASSERT_TRUE(noScale.open(raw.directory,&error))<<error.toStdString();
    const auto verification=noScale.verifyFinalManifestIntegrity();
    EXPECT_TRUE(verification.ok)<<verification.errorText.toStdString();
    EXPECT_FALSE(verification.publishable);
    QFile conflict(dest+"/Projections/Proj_000001.tif");
    ASSERT_TRUE(conflict.open(QIODevice::Append));
    conflict.write("X");
    conflict.close();
    EXPECT_FALSE(live.verifyFinalManifestIntegrity().ok);
    EXPECT_NE(receive(config),0);
}

TEST(CtStation, RejectChangedIndexAndDoNotPublishAbortedScan) {
    TestEnv env;
    env.homeRequiredAxes();
    ScanRecipe r;
    r.kind=ScanKind::AreaStepCT;
    r.projectionCount=4;
    r.areaRoi={true,0,0,64,48};
    auto &acq=env.rt->acquisition();
    ASSERT_TRUE(acq.startRun(r).ok());
    const auto completed=acq.waitForCurrentRun();
    ASSERT_EQ(completed.state,RunState::Completed);
    auto m=readJsonFile(completed.runDirectory/"manifest.json");
    m.insert("state","Aborted");
    const auto src=QString::fromStdWString(completed.runDirectory.wstring());
    ASSERT_TRUE(saveJson(src+"/manifest.json",m));
    QTemporaryDir dest;
    {
        ProjectionArchive transfer;
        const auto result=transfer.advance(src,dest.path(),{});
        ASSERT_TRUE(result.error.isEmpty())<<result.error.toStdString();
        EXPECT_TRUE(result.sealed);
        EXPECT_FALSE(result.complete);
        EXPECT_FALSE(result.calibrated);
        CommittedStreamProjectionSource source;
        QString error;
        ASSERT_TRUE(source.open(result.directory,&error));
        EXPECT_FALSE(source.verifyFinalManifestIntegrity().publishable);
    }
    QFile index(src+"/index/samples-000001.jsonl");
    ASSERT_TRUE(index.open(QIODevice::Append));
    index.write("\n");
    index.close();
    QTemporaryDir other;
    ProjectionArchive transfer;
    const auto broken=transfer.advance(src,other.path(),{});
    EXPECT_FALSE(broken.error.isEmpty());
    EXPECT_EQ(broken.committed,0);
    EXPECT_FALSE(QFileInfo::exists(broken.directory+"/session_final.json"));
}
} // namespace

static void verifyPhantom(CtScanPattern pattern) {
    const bool helical=pattern==CtScanPattern::Helical;
    const bool offset=pattern==CtScanPattern::TxOffset;
    using namespace ct::acq;
    using namespace ct::station;
    QTemporaryDir source,dest;
    ScanRecipe r;
    r.kind=ScanKind::AreaStepCT;
    r.scanPattern=pattern;
    r.trajectory.pitchMm=helical?5:0;
    r.trajectory.txOffsetMm=offset?0.25:0;
    r.projectionCount=96;
    r.scanSpanDeg=helical?720:360;
    r.areaRoi={true,0,0,96,64};
    RunSessionSnapshotInfo snap;
    snap.detector.capabilities.modes.push_back({0,"Test",96,64});
    snap.stationProject=source.path().toStdWString();
    snap.geometry.sodMm=200;
    snap.geometry.sddMm=400;
    snap.geometry.pixelPitchHorizMm=snap.geometry.pixelPitchVertMm=0.25;
    RunStore run;
    ASSERT_TRUE(run.createRun(source.path().toStdWString(),"run-1234-0001",r,snap,96).ok());
    const auto path=QString::fromStdWString(run.currentRunDirectory().wstring());
    const auto config=dest.path()+"/job.json";
    const auto box=helical?QJsonArray{-4,4,-4,4,4.75,5.25}:QJsonArray{-4,4,-4,4,-0.25,0.25};
    const QJsonObject profile{{"volumeMm",box},{"autoReconstruct",true},{"version","phantom"},
        {"positiveTr","CW"},{"szToObjectZSign",1},{"effectiveAirI0",42000.0}};
    const QJsonObject modes{{"P300_AREA/0",profile}};
    QJsonObject settings{{"source",path},{"archive",dest.path()},{"schemaVersion",1},
                         {"once",false},{"profiles",modes}};
    ASSERT_TRUE(saveJson(config,settings));
    const auto root=std::filesystem::path(dest.path().toStdWString())/"run-1234-0001";
    PreviewBuffer preview;
    ct::WorkstationSettings workstation;
    workstation.mode=ct::WorkstationMode::Reconstruction;
    workstation.receiverConfig=config;
    std::atomic_bool cancel{false};
    bool previewBeforeFinish=false;
    std::future<int> worker;
    auto stop=[&] {return saveJson(dest.path()+"/stop.request",{{"stop",true}});};
    const auto guard=qScopeGuard([&] { if (worker.valid()) stop(); });
    auto waitFor=[&](auto ready) {
        for (int retry=0;retry<400;++retry) {
            if (ready(ct_acq_test::readJsonFile(root/"reconstruction.json"))) return true;
            QThread::msleep(100);
        }
        return false;
    };
    for (int k=0;k<96;++k) {
        ImageFrame f;
        f.width=96; f.height=64; f.strideBytes=192;
        f.imageMap={96,64,0,false,false,0,0,96,64};
        f.identity.sequence=k+1;
        f.identity.acquisitionEpoch=k+1;
        f.association.actualAngleDeg=std::fmod(k*r.scanSpanDeg/96.,360.);
        f.association.actualTxMm=AreaTrajectory::txCenterMm+r.trajectory.txOffsetMm;
        f.association.actualSzMm=helical?k*5./48.:0.;
        f.association.actualDzMm=*f.association.actualSzMm+12;
        f.corrections.hardwareOffset=f.corrections.hardwareGain=true;
        f.association.trusted=true;
        f.association.kind=AssociationKind::StepSettledEncoder;
        auto pixels=std::make_shared<std::vector<uint16_t>>(96*64);
        for (int x=0;x<96;++x) {
            const double u=(x-47.5)*0.125-r.trajectory.txOffsetMm;
            const auto chord=[](double s,double radius){return 2*std::sqrt(std::max(0.,radius*radius-s*s));};
            const double integral=0.07*chord(u,3.1)+0.4*chord(u-1.8*std::sin(k*3.14159265359/(helical?24:48)),0.65);
            for (int y=0;y<64;++y) (*pixels)[y*96+x]=uint16_t(std::lround(42000*std::exp(-integral)));
        }
        f.pixels=pixels;
        ASSERT_TRUE(run.appendFrame(f).ok());
        // A viewer holding a non-delete-sharing handle must not lose the new manifest.
        std::future<void> viewer;
#ifdef Q_OS_WIN
        if (offset && k==15) {
            std::promise<bool> acquired;
            auto opened=acquired.get_future();
            viewer=std::async(std::launch::async,[path,ready=std::move(acquired)]() mutable {
                QFile file(path+"/manifest.json");
                ready.set_value(file.open(QIODevice::ReadOnly));
                QThread::msleep(20);
            });
            ASSERT_TRUE(opened.get());
        }
#endif
        const auto commit=run.flushAndCommitChunk();
        ASSERT_TRUE(commit.ok())<<commit.message;
        if (k==31) {
            worker=std::async(std::launch::async,runDesktopReceiver,workstation,QString(),std::ref(cancel),&preview);
            ASSERT_TRUE(waitFor([](const auto &state) {
                return state["state"]=="Processing" && state["viewsAvailable"].toInt()==32;
            }));
            EXPECT_FALSE(std::filesystem::exists(root/"session_final.json"));
            const auto trial=preview.latest();
            previewBeforeFinish=!trial.pixels.isNull();
            const auto capture=qEnvironmentVariable("CT_STATION_SNAPSHOT_DIR");
            if (!capture.isEmpty() && !offset && !helical) {
                ASSERT_TRUE(QDir().mkpath(capture));
                EXPECT_TRUE(trial.pixels.save(QDir(capture).filePath("trial.png")));
            }
            // Simulate a lost source share, leaving the incremental reader alive.
            const auto manifest=path+"/manifest.json";
            ASSERT_TRUE(QFile::rename(manifest,manifest+".paused"));
            ASSERT_TRUE(waitFor([&](const auto &) {
                const auto status=ct_acq_test::readJsonFile(root.parent_path()/"station.json");
                return status["discovered"].toInt(-1)==0;
            }));
            ASSERT_TRUE(QFile::rename(manifest+".paused",manifest));
        }
    }
    ASSERT_TRUE(run.finalizeCompleted({96,std::nullopt,96,96,0}).ok());
    ASSERT_TRUE(waitFor([](const auto &state) {
        return state["state"]=="Completed" || state["state"]=="NotPublishable" ||
               state["state"]=="ProcessingFailed";
    }));
    ASSERT_TRUE(stop());
    const auto rc=worker.get();
    const auto capture=qEnvironmentVariable("CT_STATION_SNAPSHOT_DIR");
    if (!capture.isEmpty() && !offset && !helical) {
        // Retain only the synthetic phantom for replay in the visual test.
        const QDir projectionDir(QString::fromStdWString((root/"Projections").wstring()));
        const QDir replay(QDir(capture).filePath("Projections"));
        ASSERT_TRUE(QDir().mkpath(replay.path()));
        const auto files=projectionDir.entryList({"*.tif"}, QDir::Files);
        EXPECT_EQ(files.size(),96);
        for (const auto &name:files) {
            if (!replay.exists(name)) ASSERT_TRUE(QFile::copy(projectionDir.filePath(name),replay.filePath(name)));
        }
    }
    const auto result=ct_acq_test::readJsonFile(root/"reconstruction.json");
    ASSERT_EQ(rc,0)<<QJsonDocument(result).toJson().toStdString();
    EXPECT_EQ(result["state"].toString(),"Completed");
    EXPECT_GT(result["slices"].toInt(),0);
    const auto volume=root/result["output"].toString().toStdWString();
    EXPECT_EQ(QDir(QString::fromStdWString(volume.wstring())).entryList({"*.tif"},QDir::Files).size(),
              result["slices"].toInt());
    EXPECT_EQ(ct_acq_test::readJsonFile(volume/"recon_metadata.json")["bitDepth"].toInt(),16);
    const auto bound=readBinding(dest.path(),"run-1234-0001");
    ASSERT_FALSE(bound.isEmpty());
    EXPECT_EQ(bound["helical"].toBool(),helical);
    const auto displayed=preview.latest();
    EXPECT_FALSE(displayed.pixels.isNull());
    EXPECT_EQ(displayed.pixels.format(),QImage::Format_Grayscale16);
    EXPECT_EQ(displayed.runId,"run-1234-0001");
    if (!helical) EXPECT_TRUE(previewBeforeFinish);
    const auto directory=QString::fromStdWString(root.wstring());
    ASSERT_TRUE(verifiedVolume(directory,result,cancel));
    ASSERT_EQ(bound["volumeMm"].toArray(),box);
    auto tuned=bound["params"].toObject();
    tuned["quadratic"]=0.1;
    if (!helical) tuned["filter"]=1;
    auto invalid=bound;
    invalid["volumeMm"]=QJsonArray{0,1,0,1,0,1};
    ComputeControl refused;
    EXPECT_FALSE(reconstructRevision(dest.path(),invalid,tuned,refused).error.isEmpty());
    ComputeControl stopped;
    stopped.cancel=true;
    EXPECT_EQ(reconstructRevision(dest.path(),bound,tuned,stopped).error,"Stopped");
    EXPECT_TRUE(QDir(directory).entryList({"Revision-*.json"},QDir::Files).isEmpty());
    ComputeControl revised;
    const auto newResult=reconstructRevision(dest.path(),bound,tuned,revised);
    ASSERT_TRUE(newResult.error.isEmpty()) << newResult.error.toStdString();
    ASSERT_NE(newResult.output,result["output"].toString());
    const auto files=QDir(directory).entryList({"Revision-*.json"},QDir::Files);
    ASSERT_EQ(files.size(),1);
    const auto revision=readStationJson(directory+"/"+files.front());
    EXPECT_EQ(revision["state"].toString(),"Completed");
    EXPECT_EQ(revised.processed.load(),revision["processed"].toInt());
    EXPECT_EQ(revision["volumeMm"].toArray(),box);
    EXPECT_EQ(revision["revision"].toObject()["params"].toObject(),tuned);
    EXPECT_EQ(revision["revision"].toObject()["originalOutput"],result["output"]);
    EXPECT_EQ(revision["output"].toString(),newResult.output);
    EXPECT_TRUE(verifiedVolume(directory,revision,cancel));
    auto rejected=revision;
    rejected["state"]="ProcessingFailed";
    ASSERT_TRUE(saveJson(directory+"/Revision-failed.json",rejected));
    rejected=revision;
    auto foreign=revision["revision"].toObject();
    foreign["sourceRunId"]="run-1234-0002";
    rejected["revision"]=foreign;
    ASSERT_TRUE(saveJson(directory+"/Revision-foreign.json",rejected));
    const auto history=editableRecipe(dest.path(),"run-1234-0001")["history"].toArray();
    ASSERT_EQ(history.size(),1);
    EXPECT_EQ(history.first().toObject()["params"].toObject(),tuned);
    EXPECT_EQ(ct_acq_test::readJsonFile(root/"reconstruction.json"),result);
    EXPECT_EQ(readBinding(dest.path(),"run-1234-0001"),bound);
    EXPECT_TRUE(verifiedVolume(directory,result,cancel));
    EXPECT_FALSE(QFileInfo::exists(dest.path()+"/RecipeSync/run-1234-0001.json"));
    auto mismatch=result;
    mismatch["width"]=result["width"].toInt()+1;
    EXPECT_FALSE(verifiedVolume(directory,mismatch,cancel));
    if (offset) {
        // A complete file list can still contain a truncated slice. Reuse the
        // unmodified result once, then recover to a different volume on restart.
        ASSERT_TRUE(QFile::remove(dest.path()+"/stop.request"));
        settings["once"]=true;
        ASSERT_TRUE(saveJson(config,settings));
        ASSERT_EQ(receive(config),0);
        EXPECT_EQ(ct_acq_test::readJsonFile(root/"reconstruction.json"),result);
        const auto first=QString::fromStdWString((volume/"slice_0000.tif").wstring());
        ASSERT_TRUE(QFile::resize(first,16));
        EXPECT_FALSE(verifiedVolume(directory,result,cancel));
        ASSERT_EQ(receive(config),0);
        const auto repaired=ct_acq_test::readJsonFile(root/"reconstruction.json");
        EXPECT_NE(repaired["output"],result["output"]);
        EXPECT_EQ(repaired["state"].toString(),"Completed");
        EXPECT_TRUE(verifiedVolume(directory,repaired,cancel));
        EXPECT_EQ(QFileInfo(first).size(),16);
        EXPECT_TRUE(editableRecipe(dest.path(),"run-1234-0001")["history"].toArray().isEmpty());
        return;
    }
    ComputeControl offline;
    offline.requestYield(true);
    auto replay=std::async(std::launch::async,[&]{
        return reconstruct(QString::fromStdWString(root.wstring()),profile,offline);
    });
    const auto resume=qScopeGuard([&]{offline.requestYield(false);});
    // Auto-COR is non-interruptible. Wait for its first safe boundary using
    // the same computation deadline as the initial pass, including Debug builds.
    ASSERT_TRUE(waitFor([&](const auto &state) {
        return (offline.parked && state["state"]=="Paused") ||
               replay.wait_for(std::chrono::milliseconds(0))==std::future_status::ready;
    }));
    if (!offline.parked) {
        const auto reason=replay.get();
        FAIL()<<"Replay exited before parking: "<<reason.toStdString();
    }
    EXPECT_EQ(ct_acq_test::readJsonFile(root/"reconstruction.json")["state"].toString(),"Paused");
    offline.requestYield(false);
    const auto reason=replay.get();
    EXPECT_TRUE(reason.isEmpty())<<reason.toStdString();
    EXPECT_EQ(ct_acq_test::readJsonFile(root/"reconstruction.json")["state"].toString(),"Completed");
}
TEST(CtStation, HelicalPhantomAutomaticallyExportsOnCompletion) {
    verifyPhantom(ct::acq::CtScanPattern::Helical);
}
TEST(CtStation, CircularPhantomAutomaticallyExportsOnCompletion) {
    verifyPhantom(ct::acq::CtScanPattern::StandardCircular);
}
TEST(CtStation, TxPhantomAutomaticallyExportsOnCompletion) {
    verifyPhantom(ct::acq::CtScanPattern::TxOffset);
}
