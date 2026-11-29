#include <xrayworx/QtSource.h>

#include <QCoreApplication>
#include <QEventLoop>
#include <QThread>
#include <QTimer>
#include <atomic>
#include <iostream>

namespace {

int gFailures = 0;

void expect(bool cond, const char *expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define EXPECT(x) expect((x), #x, __LINE__)

xrayworx::Result waitCommand(xrayworx::QtSource &src, quint64 expectedId) {
    QEventLoop loop;
    xrayworx::Result out = xrayworx::Result::failure(
        xrayworx::ErrorCode::Timeout, "waitCommand", "command timed out");
    auto conn = QObject::connect(
        &src, &xrayworx::QtSource::commandFinished, &loop,
        [&](quint64 id, const xrayworx::Result &res) {
            if (id == expectedId) {
                out = res;
                loop.quit();
            }
        });
    QTimer::singleShot(3000, &loop, &QEventLoop::quit);
    loop.exec();
    QObject::disconnect(conn);
    return out;
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    xrayworx::SimulatedOptions opts;
    opts.commandSettleMs = 10;
    std::shared_ptr<xrayworx::SimulatedControl> ctrl;
    xrayworx::QtSource src(xrayworx::makeSimulatedBackend(opts, &ctrl));

    int stateChanges = 0;
    int progressEvents = 0;
    int flashoverEvents = 0;
    QObject::connect(&src, &xrayworx::QtSource::stateChanged,
                     &app, [&](xrayworx::State) { ++stateChanges; });
    QObject::connect(&src, &xrayworx::QtSource::maintenanceProgress,
                     &app, [&](const xrayworx::MaintenanceProgress &) { ++progressEvents; });
    QObject::connect(&src, &xrayworx::QtSource::flashoverDetected,
                     &app, [&](quint32, bool) { ++flashoverEvents; });

    // Wrong-thread submission must return 0
    std::atomic<quint64> crossThreadId{999};
    QThread *worker = QThread::create([&]() {
        crossThreadId.store(src.connectDevice());
    });
    worker->start();
    worker->wait();
    delete worker;
    EXPECT(crossThreadId.load() == 0);

    // Connect -> StartUp -> SetParams -> XRayOn -> Flashover -> Reset -> Disconnect
    const quint64 idConn = src.connectDevice();
    EXPECT(idConn != 0);
    EXPECT(static_cast<bool>(waitCommand(src, idConn)));

    xrayworx::MaintenanceOptions mo;
    mo.kind = xrayworx::AutoFunction::StartUp;
    EXPECT(static_cast<bool>(waitCommand(src, src.runMaintenance(mo))));
    EXPECT(progressEvents >= 1);

    EXPECT(static_cast<bool>(waitCommand(src, src.setParameters({160.0, 250.0}))));
    EXPECT(static_cast<bool>(waitCommand(src, src.requestXRayOn())));
    EXPECT(src.snapshot().state == xrayworx::State::Emitting);

    ctrl->injectFlashover(true);
    EXPECT(static_cast<bool>(waitCommand(src, src.query())));
    // Drain one timer tick for signals
    QEventLoop drain;
    QTimer::singleShot(30, &drain, &QEventLoop::quit);
    drain.exec();
    EXPECT(flashoverEvents >= 1);
    EXPECT(src.snapshot().state == xrayworx::State::Faulted);

    ctrl->clearFlashoverLock();
    EXPECT(static_cast<bool>(waitCommand(src, src.resetFault())));
    EXPECT(src.snapshot().state == xrayworx::State::Ready);

    EXPECT(static_cast<bool>(waitCommand(src, src.disconnectDevice())));
    EXPECT(src.snapshot().state == xrayworx::State::Disconnected);
    EXPECT(stateChanges >= 4);

    if (gFailures != 0) {
        std::cerr << "QtTests FAILED with " << gFailures << " error(s)\n";
        return 1;
    }
    std::cout << "QtTests PASSED\n";
    return 0;
}
