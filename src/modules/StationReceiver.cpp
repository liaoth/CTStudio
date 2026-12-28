#include "StationReceiver.h"
#include "processing/recon/ReconComputeLease.h"
#include "Logging.h"
#include "diagnostics/DiagnosticRegistry.h"
#include <QDir>
#include <QScopeGuard>
#include <QElapsedTimer>
#include <QStandardPaths>
#include <QFile>
#include <QJsonDocument>
#include <QJsonArray>
#include <QUuid>
#include <QLockFile>
#include <QThread>
#include <future>
#include <map>

namespace ct::station {
namespace {
QStringList discover(const QString &root) {
    if (QFileInfo::exists(root+"/manifest.json")) return {root};
    QStringList paths{root};
    for (const QString &pattern : {"????","CT","*",".capture-*","runs","run-*"}) {
        QStringList next;
        for (const auto &parent : paths)
            for (const auto &f : QDir(parent).entryInfoList({pattern},
                QDir::Dirs|QDir::NoDotAndDotDot|QDir::Hidden|QDir::NoSymLinks,QDir::Name|QDir::Reversed))
                next.append(f.absoluteFilePath());
        paths=std::move(next);
    }
    return paths;
}

struct Job {
    ProjectionArchive archive;
    Transfer status;
    ComputeControl control;
    QJsonObject profile;
    bool online=false;
    std::future<QString> compute;
    bool requested=false, computeFinished=false;
    QString lastError;
    bool done=false;
    ~Job() {control.cancel=true;}
};
}

// Isolated workstation process. Never initialize AcquisitionRuntime or a hardware backend.
static int runReceiver(const QJsonObject &config,std::atomic_bool &stopRequested,PreviewBuffer *preview=nullptr) {
    const auto src=QDir::fromNativeSeparators(config["source"].toString());
    const auto dest=QDir::fromNativeSeparators(config["archive"].toString());
    const auto profiles=config["profiles"].toObject();
    const bool once=config["once"].toBool(false);
    if ((config.contains("once") && !config["once"].isBool()) ||
        (config.contains("profiles") && !config["profiles"].isObject()) ||
        config["schemaVersion"].toInt()!=1 || src.isEmpty() || dest.isEmpty() ||
        !QDir::isAbsolutePath(src) || !QDir::isAbsolutePath(dest) || QDir(src)==QDir(dest) ||
        !QDir().mkpath(dest)) return 2;
    QLockFile lock(dest+"/.station.lock");
    lock.setStaleLockTime(0);
    if (!lock.tryLock(0)) return 3;
    const auto statusFile=dest+"/station.json";
    ct::diag::ScopedDiagnosticProvider diagnostics("ct.receiver",[statusFile] {
        return std::vector<ct::diag::DiagnosticAttachment>{{"station/summary.json",
            QJsonDocument(readStationJson(statusFile)).toJson()}};
    });
    QElapsedTimer elapsed;
    elapsed.start();
    std::map<QString,Job> jobs;
    const auto stopFile=dest+"/stop.request";
    if (QFileInfo::exists(stopFile)) return 4;
    auto stop=[&]{return stopRequested.load() || QFileInfo::exists(stopFile);};
    bool failed=false;
    // Only status counters leave the archive. Keep the list bounded on long-running stations.
    auto publish=[&](bool online,int discovered,int errors,bool busy) {
        QJsonArray rows;
        for (int active=1;active>=0 && rows.size()<32;--active) {
            for (auto it=jobs.rbegin();it!=jobs.rend() && rows.size()<32;++it) {
                auto &job=it->second;
                const auto &s=job.status;
                if (s.directory.isEmpty() || int(!job.done)!=active) continue;
                const auto result=readStationJson(s.directory+"/reconstruction.json");
                auto state=result["state"].toString();
                if (!s.error.isEmpty()) state="TransferError";
                else if (s.sealed && !s.complete) state="Incomplete";
                else if (state.isEmpty()) state=s.complete?"Archived":"Receiving";
                rows.append(QJsonObject{{"id",QFileInfo(s.directory).fileName()},
                    {"committed",s.committed},{"planned",s.planned},{"state",state},
                    {"processed",result["processed"].toInt()},{"slices",result["slices"].toInt()},
                    {"complete",s.complete},{"calibrated",s.calibrated}});
            }
        }
        return saveJson(statusFile,{{"schemaVersion",1},{"sourceAvailable",online && QDir(src).exists()},
            {"online",online},{"heartbeat",QUuid::createUuid().toString(QUuid::Id128)},
            {"discovered",discovered},{"transferErrors",errors},{"reconstructing",busy},{"jobs",rows}});
    };
    const auto reportOffline=qScopeGuard([&]{publish(false,int(jobs.size()),0,false);});
    do {
        const auto runs=discover(src);
        bool busy=false, catchingUp=false;
        int errors=0;
        Job *activeOffline=nullptr,*activeLive=nullptr,*offline=nullptr,*live=nullptr;
        for (auto &[path,job] : jobs) {
            if (!job.compute.valid()) continue;
            if (job.compute.wait_for(std::chrono::seconds(0))==std::future_status::ready) {
                const auto reason=job.compute.get();
                if (!reason.isEmpty()) {
                    failed=true;
                    ct::logging::log(ct::logging::Level::Warn,"CT.Station",reason.toStdString());
                }
                job.computeFinished=true;
                job.done=job.status.sealed;
            } else {
                busy=true;
                (job.online ? activeLive : activeOffline)=&job;
            }
        }
        for (const auto &path : runs) {
            if (stop()) break;
            auto &job=jobs[path];
            if (job.done) continue;
            auto &s=job.status;
            if (!s.sealed) {
                const auto before=s.committed;
                s=job.archive.advance(path,dest,profiles,once?nullptr:&stopRequested);
                catchingUp |= s.committed-before>=8 && !s.sealed;
                if (!s.error.isEmpty()) {
                    if (once) failed=true;
                    ++errors;
                    if (job.lastError!=s.error) {
                        ct::logging::log(ct::logging::Level::Warn,"CT.Station",s.error.toStdString());
                        job.lastError=s.error;
                    }
                    continue;
                }
                job.lastError.clear();
                if (s.sealed && s.directory.isEmpty()) {job.done=true; continue;}
                if (s.sealed) ct::logging::log(ct::logging::Level::Info,"CT.Station",
                    QString("Archive sealed complete=%1 views=%2 elapsedMs=%3").arg(s.complete).arg(s.committed)
                    .arg(elapsed.elapsed()).toStdString());
                if (s.committed>0 && (s.sealed || s.committed!=before) && !saveJson(s.directory+"/receipt.json",{
                    {"schemaVersion",1},{"committed",s.committed},{"planned",s.planned},
                    {"complete",s.complete},{"sealed",s.sealed},{"calibrated",s.calibrated}})) failed=true;
            }
            if (job.computeFinished) {job.done=s.sealed; continue;}
            if (s.committed<1) {
                if (s.sealed) {job.done=true; failed=true;}
                continue;
            }
            const auto recipe=readStationJson(s.directory+"/Capture/recipe.json");
            auto profile=profiles[recipe["pair"].toString()+"/"+
                                        QString::number(recipe["detectorModeId"].toInt(-1))].toObject();
            if (recipe.contains("stationRecipe")) profile["stationRecipe"]=recipe["stationRecipe"];
            job.requested=profile["autoReconstruct"].toBool(false);
            if (!job.requested || !s.calibrated || (s.sealed && !s.complete)) {
                if (s.sealed) {
                    if (job.requested && !s.calibrated) {
                        saveJson(s.directory+"/reconstruction.json",{{"schemaVersion",1},{"state","WaitingForCalibration"}});
                        failed=true;
                    }
                    if (!s.complete) failed=true;
                    job.done=true;
                }
                continue;
            }
            if (!job.compute.valid() && (s.sealed || (!once && s.live))) {
                const auto previous=readStationJson(s.directory+"/reconstruction.json");
                if (s.complete && previous["state"]=="Completed" &&
                    verifiedVolume(s.directory,previous,stopRequested)) {
                    job.done=true;
                    continue;
                }
                job.profile=profile;
                job.online |= s.live;
                auto &next=job.online ? live : offline;
                if (!next) next=&job;
            }
        }
        // No new worker starts until the offline algorithm confirms a safe boundary.
        if (activeOffline) activeOffline->control.requestYield(
            activeLive || live || recon::ReconComputeLease::onlinePending());
        Job *next=nullptr;
        if (!activeLive) {
            if (live && (!activeOffline || activeOffline->control.parked)) next=live;
            if (!live && !activeOffline) next=offline;
        }
        if (next) {
            busy=true;
            next->control.preview=preview;
            next->control.online=next->online;
            next->compute=std::async(std::launch::async,[dir=next->status.directory,next]() -> QString {
                try { return reconstruct(dir,next->profile,next->control); }
                catch (...) { return "ComputationException"; }
            });
        }
        if (!publish(true,int(runs.size()),errors,busy)) return 5;
        if (once && !busy) {
            if (runs.isEmpty() || failed) return 6;
            for (const auto &[path,job] : jobs)
                if (!job.done) return 7;
            return 0;
        }
        if (!stop() && !catchingUp) QThread::msleep(500);
    } while (!stop());
    for (auto &[path,job] : jobs) job.control.cancel=true;
    return 0;
}
int receive(const QString &configPath) {
    try {
        std::atomic_bool stop{false};
        return runReceiver(readStationJson(configPath),stop);
    } catch (...) {
        ct::logging::log(ct::logging::Level::Error,"CT.Station","Receiver failed");
        return 8;
    }
}
int runDesktopReceiver(const WorkstationSettings &s,const QString &localRoot,std::atomic_bool &stop,PreviewBuffer *preview) {
    try {
        const auto config=desktopConfig(s,localRoot);
        if (config.isEmpty()) return 2;
        ct::logging::log(ct::logging::Level::Info,"CT.Station","Starting desktop receiver");
        const int rc=runReceiver(config,stop,preview);
        ct::logging::log(rc?ct::logging::Level::Warn:ct::logging::Level::Info,"CT.Station",
                         "Desktop receiver stopped, code="+std::to_string(rc));
        return rc;
    } catch (...) { return 8; }
}
int runStandalone(const QString &configPath) {
    const auto root=QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    ct::logging::initialize((root+"/receiver-logs").toStdWString(),"ct-receiver",false);
    const auto shutdown=qScopeGuard([] {ct::logging::shutdown();});
    return receive(configPath);
}
} // namespace ct::station
