#pragma once
#include <functional>
#include "DomainTypes.h"
#include <QString>
#include <QJsonObject>
#include <QJsonArray>
#include <memory>
namespace ct::acq {
struct PreviewImagePacket;
struct CaptureOptions {
    QString root, dr = "tif", ct = "tif", part;
    int cacheGiB = 64;
    bool retainStepCache = false;
    bool prepare() const;
    QString create(bool tomography, QString name) const;
};
struct ScanGeometry {
    double sod = 0, sdd = 0, pitchX = 0, pitchY = 0;
    DetectorImageMap image;
    bool valid() const;
    static ScanGeometry from(const MotionSnapshot &, const DetectorSnapshot &);
    QJsonObject vg(int width, int height, double span, const QJsonArray &angles) const;
};
bool saveCaptureImage(const QString &, const QByteArray &, int w, int h, int bits, QString &error,
                      double pitchX = 0.139, double pitchY = 0.139);
QString recoverCapture(const QString &task, const CaptureOptions &, QString &result);
QString exportCapture(const QString &run, const QString &dest, const ScanRecipe &, const CaptureOptions &,
                      const ScanGeometry &, quint64 expected, QString saveTask = {});
struct RecordingStatus {
    bool recording = false;
    quint64 saved = 0, bytes = 0;
    QString error, directory;
};
class PreviewWriter {
    struct Impl;
    std::unique_ptr<Impl> impl;

  public:
    PreviewWriter();
    ~PreviewWriter();
    void feed(const PreviewImagePacket &, double pitchX = 0.139, double pitchY = 0.139, bool overflowAfter = false);
    void bindRecording(std::function<quint64(bool)> select);
    void reset();
    bool start(const CaptureOptions &, bool single);
    void stop();
    RecordingStatus status() const;
};
} // namespace ct::acq
