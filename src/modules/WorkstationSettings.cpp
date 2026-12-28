#include "StationReceiver.h"
#include <QDir>
#include <QFile>
#include <QJsonDocument>
#include <QLockFile>

namespace ct::station {
namespace {
bool absolute(const QString &path) {
    if (path.isEmpty() || path.contains(QChar::Null) || path!=path.trimmed()) return false;
    const auto p=QDir::fromNativeSeparators(path);
    return QFileInfo(p).isAbsolute() && !p.startsWith(':') && !p.contains("://");
}
bool localJson(const QString &path) {
    return absolute(path) && !QDir::fromNativeSeparators(path).startsWith("//") &&
           path.endsWith(".json",Qt::CaseInsensitive);
}
QJsonObject readObject(const QString &file) {
    QFile f(file);
    if (!f.open(QIODevice::ReadOnly) || f.size()>1024*1024) return {};
    return QJsonDocument::fromJson(f.readAll()).object();
}
}

QString layoutId(WorkstationMode mode) {
    if (mode==WorkstationMode::Acquisition) return "CTStudioAcquisition";
    if (mode==WorkstationMode::Reconstruction) return "CTStudioReconstruction";
    return "CTStudio";
}

bool validDeployment(const WorkstationSettings &s) {
    if ((!s.progressRoot.isEmpty() && !absolute(s.progressRoot)) ||
        (!s.localConfig.isEmpty() && !localJson(s.localConfig)) ||
        (!s.receiverConfig.isEmpty() && !localJson(s.receiverConfig))) return false;
    return s.mode==WorkstationMode::Single || s.mode==WorkstationMode::Acquisition ||
           s.mode==WorkstationMode::Reconstruction;
}

bool loadDeployment(const QString &file,WorkstationSettings &out) {
    if (!QFileInfo::exists(file)) {out={}; return true;}
    const auto obj=readObject(file);
    if (obj["schemaVersion"].toInt()!=1 || !obj["progressRoot"].isString() ||
        !obj["receiverConfig"].isString() || !obj["localConfig"].isString()) return false;
    WorkstationSettings s{WorkstationMode(obj["mode"].toInt(-1)),obj["progressRoot"].toString(),
                          obj["receiverConfig"].toString(),obj["localConfig"].toString()};
    if (!validDeployment(s)) return false;
    out=s;
    return true;
}

bool saveDeployment(const QString &file,const WorkstationSettings &s) {
    if (!validDeployment(s)) return false;
    QLockFile lock(file+".lock");
    WorkstationSettings current;
    if (!lock.tryLock(0) || !loadDeployment(file,current)) return false;
    return saveJson(file,{{"schemaVersion",1},{"mode",int(s.mode)},{"progressRoot",s.progressRoot},
                          {"receiverConfig",s.receiverConfig},{"localConfig",s.localConfig}});
}

QJsonObject desktopConfig(const WorkstationSettings &s,const QString &localRoot) {
    if (!validDeployment(s) || !s.receives()) return {};
    const bool single=s.mode==WorkstationMode::Single;
    auto config=readObject(single?s.localConfig:s.receiverConfig);
    if (config["schemaVersion"].toInt()!=1 ||
        (config.contains("profiles") && !config["profiles"].isObject())) return {};
    const auto archive=QDir::fromNativeSeparators(config["archive"].toString());
    if (!absolute(archive) || archive.startsWith("//")) return {};
    if (single) {
        if (QDir::fromNativeSeparators(localRoot).startsWith("//")) return {};
        config["source"]=localRoot;
    }
    const auto source=config["source"].toString();
    if (!absolute(source) || QDir::cleanPath(source).compare(QDir::cleanPath(archive),Qt::CaseInsensitive)==0)
        return {};
    config["once"]=false;
    return config;
}
} // namespace ct::station
