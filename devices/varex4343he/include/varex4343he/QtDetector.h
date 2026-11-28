#pragma once

#include "Detector.h"
#include <QMetaType>
#include <QObject>
#include <memory>

#if defined(VAREX4343HE_STATIC)
#define VAREX4343HE_QT_API
#elif defined(VAREX4343HE_QT_BUILD)
#define VAREX4343HE_QT_API __declspec(dllexport)
#else
#define VAREX4343HE_QT_API __declspec(dllimport)
#endif

namespace varex4343he {
// All methods must be called on this QObject's thread. The core performs SDK
// work on its own thread. A zero command ID means wrong-thread submission.
class VAREX4343HE_QT_API QtDetector final : public QObject {
    Q_OBJECT
public:
    explicit QtDetector(std::unique_ptr<Backend> backend = makeSimulatedBackend(),
                        QObject *parent = nullptr);
    ~QtDetector() override;

    quint64 connectDevice(ConnectionOptions options);
    quint64 disconnectDevice();
    quint64 query();
    quint64 configure(AcquisitionOptions options);
    quint64 setCorrections(Corrections options);
    quint64 start();
    quint64 trigger();
    quint64 stop();
    quint64 calibrate(CalibrationOptions options);
    quint64 confirmXRay(bool enabled);
    quint64 cancel();
    quint64 exportTemplate(TemplateKind kind, std::filesystem::path package);
    quint64 importTemplate(TemplateKind kind, std::filesystem::path package);
    Snapshot snapshot() const;

    // One frame remains owned by the adapter until consumed. No pixel payloads
    // are posted through Qt's event queue. Consumers must drain this method.
    std::optional<Frame> takeLatestFrame();

signals:
    void commandFinished(quint64 commandId, varex4343he::Result result);
    void stateChanged(varex4343he::State state);
    void calibrationProgress(varex4343he::CalibrationProgress progress);
    void errorOccurred(varex4343he::Result result);
    void frameAvailable();

private:
    bool onOwnerThread() const;
    quint64 submit(std::future<Result> future, bool clearFrames = false);
    void poll();
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace varex4343he

Q_DECLARE_METATYPE(varex4343he::Result)
Q_DECLARE_METATYPE(varex4343he::State)
Q_DECLARE_METATYPE(varex4343he::CalibrationProgress)
