#pragma once
#include "AppSettingsTypes.h"
#include <QJsonObject>
#include <QImage>
#include <QString>
#include <atomic>
#include <memory>
#include <mutex>

namespace ct::recon { class IIncrementalReconSession; }

namespace ct::station {
struct Transfer {
    QString directory;
    QString error;
    int committed = 0;
    int planned = 0;
    bool live = false;
    bool sealed = false;
    bool complete = false;
    bool calibrated = false;
};

// One reader per source run. All filesystem operations belong on a worker.
class ProjectionArchive {
public:
    ProjectionArchive();
    ~ProjectionArchive();
    Transfer advance(const QString &source, const QString &root, const QJsonObject &profiles,
                     const std::atomic_bool *cancel = nullptr);
private:
    struct State;
    std::unique_ptr<State> state_;
};

QJsonObject readStationJson(const QString &file);
bool verifiedVolume(const QString &directory, const QJsonObject &result, const std::atomic_bool &cancel);
bool saveJson(const QString &file, const QJsonObject &data);
int runStandalone(const QString &configPath);
int receive(const QString &configPath);
struct PreviewFrame {
    QImage pixels;
    QString runId;
    int views=0;
    double zMm=0, centerPx=0;
};
class PreviewBuffer {
public:
    void submit(PreviewFrame frame);
    PreviewFrame latest() const;
private:
    mutable std::mutex mutex_;
    PreviewFrame frame_;
};
int runDesktopReceiver(const WorkstationSettings &,const QString &localRoot,std::atomic_bool &stop,
                       PreviewBuffer *preview=nullptr);
QJsonObject readProgress(const QString &root);
QJsonObject desktopConfig(const WorkstationSettings &,const QString &localRoot);
bool loadDeployment(const QString &file,WorkstationSettings &out);
bool saveDeployment(const QString &file,const WorkstationSettings &settings);
bool validDeployment(const WorkstationSettings &settings);
QString layoutId(WorkstationMode mode);

// Only requestPause may cross into the worker. Resume and teardown run on its owning thread.
struct ComputeControl {
    bool online=false;
    PreviewBuffer *preview=nullptr;
    std::atomic_bool cancel{false}, parked{false}, yield{false};
    std::atomic_int processed{0};
    void requestYield(bool value);
    void waitForResume();
    void attach(recon::IIncrementalReconSession *session);
private:
    std::mutex mutex_;
    recon::IIncrementalReconSession *session_=nullptr;
};
struct RevisionResult {
    QString error, output;
};
RevisionResult reconstructRevision(const QString &archive,const QJsonObject &binding,
                                   const QJsonObject &params,ComputeControl &control);
QString reconstruct(const QString &directory, const QJsonObject &profile,
                    ComputeControl &control);
} // namespace ct::station
