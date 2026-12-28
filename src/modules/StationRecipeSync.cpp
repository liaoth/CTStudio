#include "StationRecipeSync.h"
#include "StationReceiver.h"
#include "Logging.h"
#include "acquisition/StationRecipeStore.h"
#include "processing/recon/ReconSessionTypes.h"
#include <QCryptographicHash>
#include <QDir>
#include <QDateTime>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLockFile>
#include <QRegularExpression>

namespace ct::station {
namespace {
bool validRun(const QString &run) {
    static const QRegularExpression re("\\Arun-[0-9]{1,20}-[0-9]{1,20}\\z");
    return re.match(run).hasMatch();
}
QString digest(const QJsonObject &obj) {
    return QString::fromLatin1(QCryptographicHash::hash(QJsonDocument(obj).toJson(QJsonDocument::Compact),
                                                        QCryptographicHash::Sha256).toHex());
}
QString patchPath(const QString &root,const QString &run) {
    return QDir(root).filePath("RecipeSync/"+run+".json");
}
QString ackPath(const QString &root,const QString &run) {
    return QDir(root).filePath(".station-ack/"+run+".json");
}
const QStringList kernels{"RamLak","SheppLogan","Cosine","Hamming","Hann"};

QJsonObject unpack(const QJsonObject &patch) {
    if (!recon::validateReconRecipePatchJson(patch)) return {};
    const auto change=patch["changedParams"].toObject();
    const auto ring=change["ringRemoval"].toObject();
    const auto bhc=change["beamHardening"].toObject();
    const auto coeffs=bhc["polyCoeffs"].toArray();
    if (coeffs.size()!=3) return {};
    QJsonObject params{{"filter",int(kernels.indexOf(change["filterKernel"].toString()))},
        {"ring",ring["enabled"]},{"radius",ring["radiusPx"]},{"strength",ring["strength"]},
        {"quadratic",coeffs.at(1)}};
    auto expected=createPatch(patch,params);
    if (expected.isEmpty()) return {};
    expected["createdAtUtc"]=patch["createdAtUtc"];
    if (expected!=patch) return {};
    return {{"schemaVersion",1},{"sourceRunId",patch["sourceRunId"]},{"scanRecipeId",patch["scanRecipeId"]},
            {"reconRecipeId",patch["reconRecipeId"]},{"baseReconRecipeVersion",patch["baseReconRecipeVersion"]},
            {"params",params}};
}
}

QJsonObject readBinding(const QString &archive,const QString &run) {
    if (archive.isEmpty() || !validRun(run)) return {};
    const auto root=QDir(archive).filePath(run);
    const auto recipe=readStationJson(root+"/Capture/recipe.json");
    const auto binding=recipe["stationRecipe"].toObject();
    const auto original=readStationJson(root+"/reconstruction.json");
    if (binding.isEmpty() || binding["sourceRunId"]!=run ||
        readStationJson(root+"/scan_session.json")["stationRecipe"].toObject()!=binding ||
        original["schemaVersion"].toInt()!=1 || original["state"]!="Completed" ||
        !readStationJson(root+"/receipt.json")["complete"].toBool()) return {};
    auto result=binding;
    result["originalOutput"]=original["output"];
    result["volumeMm"]=original["volumeMm"];
    result["syncSubmitted"]=QFileInfo::exists(patchPath(archive,run));
    result["helical"]=recipe["scanPattern"]=="Helical";
    return result;
}

QJsonObject editableRecipe(const QString &archive,const QString &run) {
    auto binding=readBinding(archive,run);
    if (binding.isEmpty()) return {};
    const QDir root(QDir(archive).filePath(run));
    static const QRegularExpression volume("^Volume-[a-f0-9]{32}$");
    QJsonArray history;
    for (const auto &file:root.entryInfoList({"Revision-*.json"},QDir::Files|QDir::NoSymLinks,QDir::Time)) {
        const auto data=readStationJson(file.absoluteFilePath());
        const auto rev=data["revision"].toObject();
        const auto params=rev["params"].toObject();
        const auto output=data["output"].toString();
        if (data["schemaVersion"].toInt()!=1 || data["state"]!="Completed" ||
            data["volumeMm"]!=binding["volumeMm"] || rev["sourceRunId"]!=run ||
            rev["originalOutput"]!=binding["originalOutput"] || rev["reconRecipeId"]!=binding["reconRecipeId"] ||
            rev["baseReconRecipeVersion"]!=binding["baseReconRecipeVersion"] ||
            !acq::validRecipeParams(params,binding["helical"].toBool()) ||
            !volume.match(output).hasMatch()) continue;
        history.append(QJsonObject{{"output",output},{"params",params},
            {"time",file.lastModified().toString("yyyy-MM-dd HH:mm:ss")}});
    }
    binding["history"]=history;
    return binding;
}

QJsonObject createPatch(const QJsonObject &binding,const QJsonObject &params) {
    if (!acq::validRecipeParams(params,binding["helical"].toBool())) return {};
    recon::ReconRecipePatch p;
    p.sourceRunId=binding["sourceRunId"].toString();
    p.scanRecipeId=binding["scanRecipeId"].toString();
    p.reconRecipeId=binding["reconRecipeId"].toString();
    p.baseReconRecipeVersion=binding["baseReconRecipeVersion"].toInt(-1);
    if (!validRun(p.sourceRunId) || p.scanRecipeId.isEmpty() || p.reconRecipeId.size()!=64 ||
        p.baseReconRecipeVersion<0) return {};
    p.filterKernel=recon::FdkFilterKernel(params["filter"].toInt());
    p.artifacts.ring.enabled=params["ring"].toBool();
    p.artifacts.ring.strength=params["strength"].toDouble();
    p.artifacts.ring.radiusPx=params["radius"].toInt();
    p.artifacts.bhc.polyCoeffs[1]=params["quadratic"].toDouble();
    p.artifacts.bhc.enabled=p.artifacts.bhc.polyCoeffs[1]>0;
    return recon::buildReconRecipePatchJson(p);
}

bool publishPatch(const QString &archive,const QJsonObject &patch) {
    const auto run=patch["sourceRunId"].toString();
    const auto update=unpack(patch);
    if (archive.isEmpty() || update.isEmpty() || !QDir().mkpath(archive+"/RecipeSync")) return false;
    const auto path=patchPath(archive,run);
    QLockFile lock(path+".lock");
    if (!lock.tryLock(0)) return false;
    if (QFileInfo::exists(path)) return unpack(readStationJson(path))==update;
    return saveJson(path,patch);
}

bool pullPatches(const QString &archive,const QString &local,const QString &project) {
    if (archive.isEmpty() || local.isEmpty() || project.isEmpty()) return false;
    const QDir folder(archive+"/RecipeSync");
    bool ok=true;
    for (const auto &name:folder.entryList({"run-*.json"},QDir::Files|QDir::NoSymLinks,QDir::Name)) {
        const auto run=QFileInfo(name).completeBaseName();
        if (!validRun(run)) continue;
        const auto target=ackPath(local,run);
        if (QFileInfo::exists(target)) continue;
        const auto patch=readStationJson(folder.filePath(name));
        const auto update=unpack(patch);
        if (update.isEmpty() || update["sourceRunId"]!=run) {ok=false;continue;}
        const auto result=acq::acceptStationRecipe(project,update);
        using Receipt=acq::RecipeReceipt;
        if (result==Receipt::Unavailable) {ok=false;continue;}
        const auto accepted=result==Receipt::Applied || result==Receipt::Duplicate;
        logging::log(accepted?logging::Level::Info:logging::Level::Warn,"CT.Station",
                     accepted?"Reconstruction recipe synchronized":"Recipe binding or version conflict");
        if (!QDir().mkpath(local+"/.station-ack") ||
            !saveJson(target,{{"schemaVersion",1},{"sourceRunId",run},{"sha256",digest(patch)},
                              {"state",accepted?"Applied":"Conflict"}})) ok=false;
    }
    return ok;
}

QString readAcknowledgement(const QString &archive,const QString &local,const QString &run) {
    if (archive.isEmpty() || local.isEmpty() || !validRun(run)) return {};
    const auto patch=readStationJson(patchPath(archive,run));
    if (patch.isEmpty()) return {};
    const auto ack=readStationJson(ackPath(local,run));
    if (ack["schemaVersion"].toInt()!=1 || ack["sourceRunId"]!=run ||
        ack["sha256"]!=digest(patch)) return "Pending";
    return ack["state"]=="Applied"?"Applied":"Conflict";
}
} // namespace ct::station
