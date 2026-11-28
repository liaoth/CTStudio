#include "AcquisitionRuntime.h"

#include <QDir>
#include <QStandardPaths>

namespace ct::acq {

AcquisitionRuntime::AcquisitionRuntime(RuntimeOptions options) {
    if (options.projectRoot.empty()) {
        QString base = QStandardPaths::writableLocation(
            QStandardPaths::AppLocalDataLocation);
        if (base.isEmpty()) base = QDir::tempPath() + QStringLiteral("/CTStudio");
        options.projectRoot = std::filesystem::path(
            (base + QStringLiteral("/projects/default")).toStdWString());
    }

    safety_ = std::make_unique<SafetyMonitorAdapter>(options.useRealHardware);

    S600SourceOptions o600;
    o600.useRealHardware = options.useRealHardware;
    o600.commandSettleMs = options.simulatedSourceSettleMs;
    s600_ = std::make_unique<S600Source>(o600);

    S300XComOptions o300;
    o300.useRealCom = options.useRealHardware;
    o300.commandSettleMs = options.simulatedSourceSettleMs;
    s300_ = std::make_unique<S300XComSource>(o300);

    D4343AdapterOptions o4343;
    o4343.useRealHardware = options.useRealHardware;
    d4343_ = std::make_unique<VarexD4343Adapter>(o4343);

    DLineAdapterOptions oLine;
    oLine.useRealHardware = options.useRealHardware;
    dline_ = std::make_unique<DLineDetector>(oLine);

    MotionAdapterOptions oMot;
    oMot.useRealHardware = options.useRealHardware;
    oMot.simulatedStepDelayMs = options.simulatedMotionStepMs;
    motion_ = std::make_unique<MotionControllerAdapter>(oMot);

    collimator_ = std::make_unique<CollimatorAdapter>(options.useRealHardware);
    filter_ = std::make_unique<FilterChangerAdapter>(options.useRealHardware);

    HardwareSuite suite{s600_.get(),      s300_.get(),   d4343_.get(),
                        dline_.get(),     motion_.get(), collimator_.get(),
                        filter_.get(),    safety_.get()};
    deviceManager_ = std::make_unique<DeviceManager>(suite, catalog_, alarms_);
    if (!options.useRealHardware) {
        (void)deviceManager_->connectAll();
    }
    acquisitionService_ = std::make_unique<AcquisitionService>(
        *deviceManager_, catalog_, alarms_, options.projectRoot);
}

AcquisitionRuntime::~AcquisitionRuntime() {
    if (acquisitionService_ && acquisitionService_->isRunningOrPaused()) {
        (void)acquisitionService_->requestStopOrAbort("Application shutdown");
        (void)acquisitionService_->waitForCurrentRun(std::chrono::milliseconds(3000));
    }
    if (deviceManager_) {
        deviceManager_->disconnectAll();
    }
}

} // namespace ct::acq
