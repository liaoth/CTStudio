#include <varex4343he/QtDetector.h>
#include <QCoreApplication>
#include <QDebug>
#include <QTimer>

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    varex4343he::QtDetector detector;
    quint64 connectId = 0;
    quint64 configureId = 0;
    quint64 disconnectId = 0;
    int received = 0;
    QObject::connect(&detector, &varex4343he::QtDetector::commandFinished, &app,
        [&](quint64 id, const varex4343he::Result &result) {
            if (!result) {
                qCritical().noquote() << QString::fromStdString(result.message);
                app.exit(1);
                return;
            }
            if (id == connectId) {
                varex4343he::AcquisitionOptions acquisition;
                acquisition.frameCount = 3;
                acquisition.frameRate = 10;
                configureId = detector.configure(acquisition);
            } else if (id == configureId) {
                detector.start();
            } else if (id == disconnectId && disconnectId != 0) {
                app.exit(received == 3 ? 0 : 1);
            }
        });
    QObject::connect(&detector, &varex4343he::QtDetector::frameAvailable, &app, [&] {
        if (auto frame = detector.takeLatestFrame()) {
            qInfo() << "Frame" << frame->sequence << frame->width << "x" << frame->height;
            if (++received == 3) disconnectId = detector.disconnectDevice();
        }
    });
    QObject::connect(&detector, &varex4343he::QtDetector::errorOccurred, &app,
        [&](const varex4343he::Result &result) {
            qCritical().noquote() << QString::fromStdString(result.message);
            app.exit(1);
        });
    QTimer::singleShot(10000, &app, [&] { qCritical() << "Example timed out"; app.exit(2); });
    connectId = detector.connectDevice({});
    return app.exec();
}
