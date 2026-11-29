#include <xrayworx/QtSource.h>

#include <QCoreApplication>
#include <QTimer>
#include <iostream>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);

    xrayworx::QtSource source(xrayworx::makeSimulatedBackend());
    int stage = 0;

    QObject::connect(&source, &xrayworx::QtSource::commandFinished,
                     &app, [&](quint64, const xrayworx::Result &res) {
        if (!res) {
            std::cerr << "Command failed [" << res.operation << "]: " << res.message << "\n";
            app.exit(1);
            return;
        }
        if (stage == 0) {
            stage = 1;
            xrayworx::MaintenanceOptions mo;
            mo.kind = xrayworx::AutoFunction::StartUp;
            source.runMaintenance(mo);
        } else if (stage == 1) {
            stage = 2;
            xrayworx::DemandParameters dp;
            dp.kv = 140.0;
            dp.currentMicroAmp = 180.0;
            source.setParameters(dp);
        } else if (stage == 2) {
            stage = 3;
            source.requestXRayOn();
        } else if (stage == 3) {
            const auto snap = source.snapshot();
            std::cout << "QtSource emitting: kV=" << snap.telemetry.actualKv
                      << " uA=" << snap.telemetry.actualCurrentMicroAmp
                      << " ready=" << (snap.telemetry.xrayReady ? "true" : "false") << "\n";
            stage = 4;
            source.requestXRayOff();
        } else if (stage == 4) {
            stage = 5;
            source.disconnectDevice();
        } else {
            app.quit();
        }
    });

    QTimer::singleShot(5000, &app, [&]() {
        std::cerr << "Qt example timed out\n";
        app.exit(2);
    });

    source.connectDevice();
    return app.exec();
}
