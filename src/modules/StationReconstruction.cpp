#include "StationReceiver.h"
#include "StationRecipeSync.h"
#include "Logging.h"
#include <thread>
#include <QLockFile>
#include "processing/helical/HelicalDatasetIO.h"
#include "acquisition/StationRecipeStore.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconProjectionSource.h"
#include "processing/recon/ReconComputeLease.h"
#include <QDir>
#include <QElapsedTimer>
#include <algorithm>
#include <QJsonArray>
#include <QThread>
#include <QScopeGuard>
#include <QUuid>
#include <cmath>

namespace ct::station {
void PreviewBuffer::submit(PreviewFrame frame) {
    std::lock_guard lock(mutex_);
    frame_=std::move(frame);
}
PreviewFrame PreviewBuffer::latest() const {
    std::lock_guard lock(mutex_);
    return frame_;
}

// This display-only image is never used as an input or an official slice.
static void publishPreview(PreviewBuffer &buffer,const QString &id,int count,
                           const recon::IncrementalPreviewSlice &slice) {
    if (!slice.ok || slice.width<=0 || slice.height<=0 ||
        slice.pixels.size()!=size_t(slice.width)*slice.height) return;
    const auto [lo,hi]=std::minmax_element(slice.pixels.begin(),slice.pixels.end());
    if (!std::isfinite(*lo) || !std::isfinite(*hi) || !(*hi>*lo)) return;
    const auto size=QSize(slice.width,slice.height);
    QImage pixels(size.boundedTo(QSize(768,768))==size?size:size.scaled(768,768,Qt::KeepAspectRatio),
                  QImage::Format_Grayscale16);
    if (pixels.isNull()) return;
    const double scale=65535.0/(double(*hi)-*lo);
    for (int y=0;y<pixels.height();++y) {
        auto *row=reinterpret_cast<quint16 *>(pixels.scanLine(y));
        const auto start=size_t(y)*slice.height/pixels.height()*slice.width;
        for (int x=0;x<pixels.width();++x) {
            const float p=slice.pixels[start+size_t(x)*slice.width/pixels.width()];
            if (!std::isfinite(p)) return;
            row[x]=quint16(std::clamp((double(p)-*lo)*scale,0.,65535.));
        }
    }
    buffer.submit({std::move(pixels),id,count,slice.zMm,slice.activeUCorPx});
}

void ComputeControl::attach(recon::IIncrementalReconSession *session) {
    std::lock_guard lock(mutex_);
    session_=session;
    if (session_ && yield) session_->requestPause();
}
void ComputeControl::requestYield(bool value) {
    std::lock_guard lock(mutex_);
    if (yield.exchange(value)!=value && session_ && value) session_->requestPause();
}

void ComputeControl::waitForResume() {
    // Serialize the handoff with requestYield so a new scan never sees a stale parked flag.
    while (true) {
        {
            std::lock_guard lock(mutex_);
            if (!yield || cancel) {
                parked=false;
                session_=nullptr;
                return;
            }
            parked=true;
        }
        QThread::msleep(50);
    }
}

// Use the same checks before committing a new volume and before reusing one
// after a restart. Never infer a complete sequence from a file count alone.
bool verifiedVolume(const QString &directory,const QJsonObject &result,const std::atomic_bool &cancel) {
    const QString name=result["output"].toString();
    const int width=result["width"].toInt(), height=result["height"].toInt();
    const int count=result["slices"].toInt();
    const QDir volume(directory+"/"+name);
    if (cancel || result["schemaVersion"].toInt()!=1 || width<=0 || height<=0 || count<=0 ||
        !name.startsWith(result["state"]=="Staged"?".Volume-":"Volume-") ||
        name.contains('/') || name.contains('\\') || name.contains(':') ||
        QFileInfo(volume.path()).isSymLink()) return false;
    const auto final=readStationJson(directory+"/session_final.json");
    const auto meta=readStationJson(volume.filePath("recon_metadata.json"));
    if (final["status"]!="Completed" || final["runId"]!=QFileInfo(directory).fileName() ||
        meta["schema"]!="ctstudio-recon-session/v1" || meta["runId"]!=final["runId"] ||
        !meta["publishable"].toBool() || meta["bitDepth"].toInt()!=16 ||
        meta["exportedSlices"].toInt()!=count) return false;
    for (const auto *field : {"scanSessionSha256","committedLogSha256"})
        if (final[field].toString().size()!=64 || meta[field]!=final[field]) return false;
    if (volume.entryList({"*.tif"},QDir::Files|QDir::NoSymLinks).size()!=count) return false;
    for (int z=0;z<count;++z) {
        const auto path=volume.filePath(QStringLiteral("slice_%1.tif").arg(z,4,10,QLatin1Char('0')));
        if (cancel || QFileInfo(path).isSymLink() ||
            !helical::validateExistingSliceTiff(path,width,height,helical::OutputBitDepth::UInt16)) return false;
    }
    return !cancel;
}

static QString reconstructTo(const QString &directory,const QJsonObject &profile,ComputeControl &control,
                             const QString &statusFile) {
    const auto &cancel=control.cancel;
    using namespace ct::recon;
    int processed=0,seen=-1;
    auto statusRecord=[&](const QString &state) {
        QJsonObject record{{"schemaVersion",1},{"state",state},{"processed",processed},
                           {"viewsAvailable",seen},{"slices",0},{"output",QString()},
                           {"volumeMm",profile["volumeMm"]}};
        if (profile.contains("revision")) record["revision"]=profile["revision"];
        return record;
    };
    auto report=[&](const QString &state) {
        control.processed=processed;
        return saveJson(statusFile,statusRecord(state));
    };
    auto fail=[&](QString status) {
        report(status);
        return status;
    };
    const auto box=profile["volumeMm"].toArray();
    if (box.size()!=6) return fail("MissingVolume");
    for (int i=0;i<6;++i) {
        if (!box[i].isDouble() || std::abs(box[i].toDouble())>10000 ||
            (i%2 && box[i].toDouble()<=box[i-1].toDouble())) return fail("InvalidVolume");
    }
    ReconRoiBox roi{box[0].toDouble(),box[1].toDouble(),box[2].toDouble(),box[3].toDouble(),
                    box[4].toDouble(),box[5].toDouble()};
    auto source=std::make_shared<CommittedStreamProjectionSource>();
    QString error;
    if (!source->open(directory,&error)) return fail("InvalidSession");
    ReconComputeLease compute(control.online);
    if (!compute.acquire(&cancel)) return fail(cancel?"Stopped":"ComputeUnavailable");
    std::unique_ptr<IIncrementalReconSession> session;
    if (source->header().modality==ReconModality::Helical)
        session=std::make_unique<HelicalIncrementalReconSession>();
    else
        session=std::make_unique<LeapIncrementalReconSession>();
    const QString name="Volume-"+QUuid::createUuid().toString(QUuid::Id128);
    IncrementalSessionOptions options;
    if (profile.contains("stationRecipe")) {
        const auto params=profile["stationRecipe"].toObject()["params"].toObject();
        if (!acq::validRecipeParams(params,source->header().modality==ReconModality::Helical))
            return fail("InvalidRecipe");
        options.filterKernel=FdkFilterKernel(params["filter"].toInt());
        options.artifacts.ring.enabled=params["ring"].toBool();
        options.artifacts.ring.strength=params["strength"].toDouble();
        options.artifacts.ring.radiusPx=params["radius"].toInt();
        options.artifacts.bhc.enabled=params["quadratic"].toDouble()>0;
        options.artifacts.bhc.polyCoeffs[1]=params["quadratic"].toDouble();
    }
    options.exportOpts.outputDir=directory+"/."+name;
    options.exportOpts.bitDepth=OutputBitDepth::UInt16;
    options.exportOpts.skipExistingSlabs=false;
    options.exportOpts.filePrefix=QStringLiteral("slice");
    options.taskId=name;
    if (!QDir().mkpath(options.exportOpts.outputDir) || !session->open(source,roi,options,&error))
        return fail("OpenFailed");
    QElapsedTimer previewClock;
    control.attach(session.get());
    const auto guard=qScopeGuard([&]{control.attach(nullptr);});
    while(!cancel.load()) {
        if (session->state()==SessionRunState::Paused) {
            if (!report("Paused")) return "StatusWriteFailed";
            compute.release();
            control.waitForResume();
            if (cancel) break;
            if (!compute.acquire(&cancel)) return fail(cancel?"Stopped":"ComputeUnavailable");
            if (!session->resumeFromPause(&error)) return fail("ResumeFailed");
            control.attach(session.get());
            seen=-1;
        }
        ProjectionSourceWatermark watermark;
        if (!source->refresh(&watermark,&error)) return fail("InvalidLog");
        if (watermark.committedContiguousCount!=seen || control.yield) {
            const auto step=session->stepIncremental(&cancel);
            processed=step.progress.processedUpToIndex;
            if (session->state()==SessionRunState::Paused) continue;
            if (!step.ok) return fail(cancel.load()?"Stopped":"ProcessingFailed");
            seen=watermark.committedContiguousCount;
            if (control.preview && seen>0 && !cancel && !control.yield &&
                (!previewClock.isValid() || previewClock.elapsed()>=1000 ||
                 seen==source->header().plannedProjectionCount)) {
                previewClock.restart();
                try {
                    auto slice=session->getPreviewSlice((roi.zMinMm+roi.zMaxMm)/2);
                    if (!slice.ok) slice=session->getPreviewSlice(roi.zMinMm);
                    if (slice.ok) publishPreview(*control.preview,QFileInfo(directory).fileName(),seen,slice);
                } catch (const std::bad_alloc &) {
                    // The optional preview must not interrupt archival or final reconstruction.
                }
            }
            if (!report("Processing")) return "StatusWriteFailed";
        }
        if (QFileInfo::exists(directory+"/session_final.json")) {
            // A final manifest can appear between refresh and stepIncremental.
            if (!source->refresh(&watermark,&error)) return fail("InvalidLog");
            if (seen!=watermark.committedContiguousCount) continue;
            const auto check=source->verifyFinalManifestIntegrity(true);
            if (!check.ok || !check.publishable) return fail("UnverifiedInput");
            if (seen!=source->header().plannedProjectionCount) return fail("IncompleteInput");
            const auto final=session->finalizeAndVerify(&cancel);
            processed=final.progress.processedUpToIndex;
            control.processed=processed;
            if (cancel.load()) return fail("Stopped");
            if (session->state()==SessionRunState::Paused) continue;
            if (!final.ok || !final.publishable || final.exportedSlices<=0) return fail("NotPublishable");
            const auto geometry=source->header().toBaseReconGeometry();
            const bool helix=source->header().modality==ReconModality::Helical;
            const double xy=helix?geometry.toHelicalParams().voxelSizeMm:geometry.voxelWidthMm;
            auto result=statusRecord("Staged");
            result["width"]=roi.nx(xy);
            result["height"]=roi.ny(xy);
            result["slices"]=roi.nz(helix?xy:geometry.voxelHeightMm);
            result["output"]="."+name;
            if (final.metadataJsonPath.isEmpty() || result["slices"].toInt()!=final.exportedSlices ||
                !verifiedVolume(directory,result,cancel)) return fail(cancel?"Stopped":"IncompleteOutput");
            if (cancel) return fail("Stopped");
            if (!QDir(directory).rename("."+name,name)) return fail("OutputCommitFailed");
            result["output"]=name;
            result["state"]="Completed";
            if (!saveJson(statusFile,result)) return "StatusWriteFailed";
            return {};
        }
        QThread::msleep(200);
    }
    session->abort(QStringLiteral("Receiver stopped"));
    return fail("Stopped");
}

QString reconstruct(const QString &directory,const QJsonObject &profile,ComputeControl &control) {
    return reconstructTo(directory,profile,control,directory+"/reconstruction.json");
}

RevisionResult reconstructRevision(const QString &archive,const QJsonObject &binding,
                                    const QJsonObject &params,ComputeControl &control) {
    const auto run=binding["sourceRunId"].toString();
    if (control.online || binding.isEmpty() || binding!=readBinding(archive,run) ||
        !acq::validRecipeParams(params,binding["helical"].toBool())) return {"InvalidRecipe",{}};
    const auto directory=QDir(archive).filePath(run);
    if (QFileInfo(directory).isSymLink()) return {"InvalidSession",{}};
    QLockFile revisionLock(directory+"/.revision.lock");
    revisionLock.setStaleLockTime(0);
    if (!revisionLock.tryLock(0)) return {"RevisionBusy",{}};
    const auto original=readStationJson(directory+"/reconstruction.json");
    if (original["state"]!="Completed" || original["output"]!=binding["originalOutput"] ||
        original["volumeMm"]!=binding["volumeMm"] || binding["volumeMm"].toArray().size()!=6 ||
        !verifiedVolume(directory,original,control.cancel))
        return {control.cancel?"Stopped":"InvalidOriginal",{}};

    const QJsonObject revision{{"sourceRunId",run},{"originalOutput",original["output"]},
        {"reconRecipeId",binding["reconRecipeId"]},{"baseReconRecipeVersion",binding["baseReconRecipeVersion"]},
        {"params",params}};
    const QJsonObject profile{{"volumeMm",binding["volumeMm"]},{"stationRecipe",revision},{"revision",revision}};
    const auto file=directory+"/Revision-"+QUuid::createUuid().toString(QUuid::Id128)+".json";
    // The coordinator observes online demand even during a long incremental call.
    // No UI thread polls the filesystem and no request can outlive the session.
    std::jthread monitor([&](std::stop_token token){
        while (!token.stop_requested() && !control.cancel) {
            control.requestYield(recon::ReconComputeLease::onlinePending());
            QThread::msleep(50);
        }
    });
    QElapsedTimer timer;
    timer.start();
    auto error=reconstructTo(directory,profile,control,file);
    const auto status=readStationJson(file);
    const auto output=status["output"].toString();
    if (error.isEmpty() && (status["state"]!="Completed" || status["revision"]!=revision ||
                            output.isEmpty() || output==original["output"].toString())) error="InvalidRevision";
    logging::log(error.isEmpty()?logging::Level::Info:logging::Level::Warn,"CT.Station",
        QString("Revision result=%1 elapsedMs=%2").arg(error.isEmpty()?"Completed":error).arg(timer.elapsed()).toStdString());
    return {error,error.isEmpty()?output:QString()};
}
} // namespace ct::station
