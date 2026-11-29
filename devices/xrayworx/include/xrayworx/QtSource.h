#pragma once

#include "Source.h"
#include <QMetaType>
#include <QObject>
#include <memory>

#if defined(XRAYWORX_STATIC)
#define XRAYWORX_QT_API
#elif defined(XRAYWORX_QT_BUILD)
#define XRAYWORX_QT_API __declspec(dllexport)
#else
#define XRAYWORX_QT_API __declspec(dllimport)
#endif

namespace xrayworx {

// Qt Core adapter for XRayWorX::Core. All public methods must be called on this
// QObject's owning thread. Zero command ID indicates wrong-thread submission.
class XRAYWORX_QT_API QtSource final : public QObject {
    Q_OBJECT
public:
    explicit QtSource(std::unique_ptr<Backend> backend = makeSimulatedBackend(),
                      QObject *parent = nullptr);
    ~QtSource() override;

    quint64 connectDevice(ConnectionOptions options = {});
    quint64 disconnectDevice();
    quint64 query();
    quint64 setParameters(DemandParameters params);
    quint64 runMaintenance(MaintenanceOptions options);
    quint64 cancelMaintenance();
    quint64 requestXRayOn();
    quint64 requestXRayOff();
    quint64 resetFault();

    Snapshot snapshot() const;

signals:
    void commandFinished(quint64 commandId, xrayworx::Result result);
    void stateChanged(xrayworx::State state);
    void telemetryUpdated(xrayworx::Telemetry telemetry);
    void maintenanceProgress(xrayworx::MaintenanceProgress progress);
    void flashoverDetected(quint32 count, bool lockingXray);
    void errorOccurred(xrayworx::Result result);

private:
    bool onOwnerThread() const;
    quint64 submit(std::future<Result> future);
    void poll();

    struct Impl;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

} // namespace xrayworx

Q_DECLARE_METATYPE(xrayworx::Result)
Q_DECLARE_METATYPE(xrayworx::State)
Q_DECLARE_METATYPE(xrayworx::Telemetry)
Q_DECLARE_METATYPE(xrayworx::MaintenanceProgress)
