#include "AppSettings.h"
#include "CtModules.h"
#include "modules/ModuleHelpers.h"
#include "acquisition/AutoExposureSession.h"

#include "imaging/ImageDocument.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/components/StatusPanels.h"
#include "ui/dialogs/LoginDialog.h"
#include "ui/dialogs/AutoExposureDialog.h"
#include "ui/dialogs/Varex4343Dialog.h"
#include "ui/dialogs/XRayWorXDialog.h"
#include "ui/windows/ImageWindow.h"

#include <workbench/Services.h>

#include <QAction>
#include <QCoreApplication>
#include <QDir>
#include <QEvent>
#include <QFileInfo>
#include <QKeySequence>
#include <QLockFile>
#include <QMessageBox>
#include <QMetaObject>
#include <QStandardPaths>
#include <QTimer>

#include <algorithm>

namespace ct {

namespace {

class UserActivityEventFilter final : public QObject {
public:
    explicit UserActivityEventFilter(acq::AcquisitionRuntime *runtime, QObject *parent = nullptr)
        : QObject(parent), runtime_(runtime) {}

protected:
    bool eventFilter(QObject *watched, QEvent *event) override {
        if (runtime_ && event) {
            switch (event->type()) {
            case QEvent::KeyPress:
            case QEvent::KeyRelease:
            case QEvent::MouseButtonPress:
            case QEvent::MouseButtonRelease:
            case QEvent::MouseButtonDblClick:
            case QEvent::MouseMove:
            case QEvent::Wheel:
            case QEvent::Shortcut:
            case QEvent::TouchBegin:
            case QEvent::TouchUpdate:
                runtime_->auth().notifyActivity();
                break;
            default:
                break;
            }
        }
        return QObject::eventFilter(watched, event);
    }

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
};

} // namespace

using workbench::CommandSize;
using workbench::DockLocation;

DeviceModule::DeviceModule(workbench::WorkbenchShell &shell,
                           acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {
    if (!runtime_) {
        ownedRuntime_ = std::make_unique<acq::AcquisitionRuntime>();
        runtime_ = ownedRuntime_.get();
    }
}

DeviceModule::~DeviceModule() {
    alive_->store(false, std::memory_order_release);
    if (aeos_) {
        aeos_->onParametersApplied = {};
        delete aeos_.data();
    }
    if (varex4343_) {
        varex4343_->onStatusFeedback = {};
        delete varex4343_.data();
    }
    if (xrayWorx_) {
        xrayWorx_->onStatusFeedback = {};
        delete xrayWorx_.data();
    }
    if (source_) {
        source_->onStatusFeedback = {};
        source_->onRequestPairSwitch = {};
        source_->onOpenS300Center = {};
        if (ownedRuntime_) source_->detachRuntime();
    }
    if (detector_) {
        detector_->onStatusFeedback = {};
        detector_->onOpenVarexCenter = {};
        if (ownedRuntime_) detector_->detachRuntime();
    }
    if (motion_) {
        motion_->onStatusFeedback = {};
        if (ownedRuntime_) motion_->detachRuntime();
    }
    if (scan_) {
        scan_->onStatusFeedback = {};
        if (ownedRuntime_) scan_->detachRuntime();
    }
    if (runtime_) {
        runtime_->detectorDirect().setStateChangedCallback({});
        runtime_->acquisition().autoExposure().cancel(
            QCoreApplication::translate("CtStudio", "Device module shutdown"));
    }
    if (safetyBanner_) {
        safetyBanner_->detachRuntime();
        if (shell_.titleBarRightWidget() == safetyBanner_.data()) {
            shell_.setTitleBarRightWidget(nullptr);
        }
        if (shell_.topBannerWidget() == safetyBanner_.data()) {
            shell_.setTopBannerWidget(nullptr);
        }
        safetyBanner_.clear();
    }
    if (activeScanTaskId_ != 0) {
        shell_.finishTask(activeScanTaskId_);
        activeScanTaskId_ = 0;
    }
    if (runtime_) {
        runtime_->acquisition().setStateChangedCallback({});
    }
    if (pollTimer_) {
        pollTimer_->stop();
        pollTimer_->disconnect();
        delete pollTimer_;
    }
    if (userActivityFilter_) {
        if (auto *app = QCoreApplication::instance()) {
            app->removeEventFilter(userActivityFilter_.data());
        }
        delete userActivityFilter_.data();
    }
    if (switchWorker_.joinable()) {
        switchWorker_.join();
    }
    if (beamOffWorker_.joinable()) {
        beamOffWorker_.join();
    }
    if (faultResetWorker_.joinable()) {
        faultResetWorker_.join();
    }
    if (startupConnectWorker_.joinable()) {
        startupConnectWorker_.join();
    }
    if (startupS300Worker_.joinable()) {
        startupS300Worker_.join();
    }
    if (startupMotionWorker_.joinable()) {
        startupMotionWorker_.join();
    }
    if (hardwareInstanceLock_) {
        hardwareInstanceLock_->unlock();
        hardwareInstanceLock_.reset();
    }
}

void DeviceModule::prepareForShutdown() {
    alive_->store(false, std::memory_order_release);
    if (runtime_) {
        if (startupMotionInFlight_.load(std::memory_order_acquire)) {
            (void)runtime_->devices().disconnectMotionOnly();
        }
        if (startupS300InFlight_.load(std::memory_order_acquire)) {
            (void)runtime_->devices().disconnectSource(acq::SourceId::S300);
        }
        if (startupConnectInFlight_.load(std::memory_order_acquire)) {
            (void)runtime_->devices().disconnectDetector(acq::DetectorId::D4343);
        }
    }
    if (startupMotionWorker_.joinable()) {
        startupMotionWorker_.join();
    }
    if (startupConnectWorker_.joinable()) {
        startupConnectWorker_.join();
    }
    if (startupS300Worker_.joinable()) {
        startupS300Worker_.join();
    }
    if (hardwareInstanceLock_) {
        hardwareInstanceLock_->unlock();
        hardwareInstanceLock_.reset();
    }
}

QString DeviceModule::moduleId() const { return QStringLiteral("ct.devices"); }

SafetyStatusBanner *DeviceModule::safetyBanner() const { return safetyBanner_.data(); }

Varex4343Dialog *DeviceModule::varex4343Dialog() const { return varex4343_.data(); }

void DeviceModule::openVarex4343Dialog(int tabIndex) {
    if (!runtime_) return;
    if (!varex4343_) {
        varex4343_ = new Varex4343Dialog(runtime_, shell_.window());
        varex4343_->onStatusFeedback = [this](const QString &msg, bool err) {
            detail::reportModuleStatus(shell_, msg, err);
            refreshPanelsAndLiveStream(nullptr, true);
        };
    }
    varex4343_->selectTab(tabIndex);
    varex4343_->refreshFromRuntime();
    varex4343_->show();
    varex4343_->raise();
    varex4343_->activateWindow();
}

void DeviceModule::triggerStartupD4343AutoConnect() {
    if (!runtime_ || !runtime_->d4343StartupAutoConnect()) return;
    if (runtime_->d4343().snapshot().connection != acq::ConnectionState::Disconnected) return;
    if (startupConnectInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (startupConnectWorker_.joinable()) {
        startupConnectWorker_.join();
    }
    detail::reportModuleStatus(
        shell_, QCoreApplication::translate("CtStudio", "Connecting configured Varex 4343HE detector..."));
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    startupConnectWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().connectDetector(acq::DetectorId::D4343);
        startupConnectInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    detail::reportModuleStatus(
                        shell_,
                        res.ok()
                            ? QCoreApplication::translate("CtStudio", "Varex 4343HE detector connected automatically on startup")
                            : QCoreApplication::translate("CtStudio", "Varex 4343HE startup auto-connect failed (remaining disconnected): %1")
                                  .arg(QString::fromUtf8(res.error.message.c_str())),
                        !res.ok());
                    refreshPanelsAndLiveStream(nullptr, true);
                },
                Qt::QueuedConnection);
        }
    });
}

XRayWorXDialog *DeviceModule::xrayWorxDialog() const { return xrayWorx_.data(); }

void DeviceModule::openXRayWorXDialog(int tabIndex) {
    if (!runtime_) return;
    if (!xrayWorx_) {
        xrayWorx_ = new XRayWorXDialog(runtime_, shell_.window());
        xrayWorx_->onStatusFeedback = [this](const QString &msg, bool err) {
            detail::reportModuleStatus(shell_, msg, err);
            refreshPanelsAndLiveStream(nullptr, true);
        };
    }
    xrayWorx_->selectTab(tabIndex);
    xrayWorx_->refreshFromRuntime();
    xrayWorx_->show();
    xrayWorx_->raise();
    xrayWorx_->activateWindow();
}

void DeviceModule::triggerStartupS300AutoConnect() {
    if (!runtime_ || !runtime_->s300StartupAutoConnect()) return;
    if (runtime_->s300().snapshot().connection != acq::ConnectionState::Disconnected) return;
    if (startupS300InFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (startupS300Worker_.joinable()) {
        startupS300Worker_.join();
    }
    detail::reportModuleStatus(
        shell_, QCoreApplication::translate("CtStudio", "Connecting configured X-RAY WorX S300 source (read-only)..."));
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    startupS300Worker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().connectSource(acq::SourceId::S300);
        startupS300InFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    detail::reportModuleStatus(
                        shell_,
                        res.ok()
                            ? QCoreApplication::translate("CtStudio", "X-RAY WorX S300 source connected automatically on startup")
                            : QCoreApplication::translate("CtStudio", "X-RAY WorX S300 startup auto-connect failed (remaining disconnected): %1")
                                  .arg(QString::fromUtf8(res.error.message.c_str())),
                        !res.ok());
                    refreshPanelsAndLiveStream(nullptr, true);
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceModule::triggerStartupMotionAutoConnect() {
    if (!runtime_ || !runtime_->motionStartupAutoConnect()) return;
    if (!runtime_->devices().motion() ||
        runtime_->devices().motion()->snapshot().connection != acq::ConnectionState::Disconnected) {
        return;
    }
    if (startupMotionInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (startupMotionWorker_.joinable()) {
        startupMotionWorker_.join();
    }
    detail::reportModuleStatus(
        shell_, QCoreApplication::translate("CtStudio", "Connecting configured OPC-UA motion PLC (read-only)..."));
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    startupMotionWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().connectMotionOnly();
        startupMotionInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    detail::reportModuleStatus(
                        shell_,
                        res.ok()
                            ? QCoreApplication::translate("CtStudio", "OPC-UA motion PLC connected automatically on startup (read-only)")
                            : QCoreApplication::translate("CtStudio", "OPC-UA motion PLC startup auto-connect failed (remaining disconnected): %1")
                                  .arg(QString::fromUtf8(res.error.message.c_str())),
                        !res.ok());
                    refreshPanelsAndLiveStream(nullptr, true);
                },
                Qt::QueuedConnection);
        }
    });
}

bool DeviceModule::tryAcquireHardwareInstanceLock(const QString &lockFilePath) {
    if (hardwareInstanceLock_ && hardwareInstanceLock_->isLocked()) {
        return true;
    }
    QString resolved = lockFilePath;
    if (resolved.isEmpty()) {
        QString base = QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
        if (base.isEmpty()) {
            base = QDir::tempPath() + QStringLiteral("/CTStudio");
        }
        resolved = QDir(base).filePath(QStringLiteral("ctstudio-hw-instance.lock"));
    }
    QDir().mkpath(QFileInfo(resolved).absolutePath());
    auto lock = std::make_unique<QLockFile>(resolved);
    lock->setStaleLockTime(0);
    if (!lock->tryLock(0)) {
        return false;
    }
    hardwareInstanceLock_ = std::move(lock);
    return true;
}

bool DeviceModule::triggerStartupAutoConnectAll(const QString &lockFilePath) {
    if (!runtime_) return false;
    const bool anyConfigured = runtime_->motionStartupAutoConnect() ||
                               runtime_->d4343StartupAutoConnect() ||
                               runtime_->s300StartupAutoConnect();
    if (!tryAcquireHardwareInstanceLock(lockFilePath)) {
        if (anyConfigured) {
            const QString msg = QCoreApplication::translate(
                "CtStudio",
                "Another CTStudio instance is already running; skipped automatic hardware connection to avoid device session contention.");
            runtime_->alarms().recordAudit(
                runtime_->devices().currentRole(), "Connect", "SYSTEM", {},
                runtime_->devices().nextCommandId(), "startupAutoConnectSkipped",
                "Another CTStudio instance holds hardware lock", true);
            detail::reportModuleStatus(shell_, msg, true);
            refreshPanelsAndLiveStream(nullptr, true);
        }
        return false;
    }
    if (!anyConfigured) return true;
    if (runtime_->motionStartupAutoConnect()) {
        triggerStartupMotionAutoConnect();
    }
    if (runtime_->d4343StartupAutoConnect()) {
        triggerStartupD4343AutoConnect();
    }
    if (runtime_->s300StartupAutoConnect()) {
        triggerStartupS300AutoConnect();
    }
    return true;
}

void DeviceModule::triggerAsyncBeamOff() {
    if (!runtime_) return;
    runtime_->acquisition().requestStopOrAbort("Operator emergency X-Ray OFF");
    if (beamOffInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (safetyBanner_) {
        safetyBanner_->setBusyFlags(true, faultResetInFlight_.load(std::memory_order_acquire));
    }
    if (beamOffWorker_.joinable()) {
        beamOffWorker_.join();
    }
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    beamOffWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().manualXRayOffAll();
        beamOffInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (safetyBanner_) {
                        safetyBanner_->setBusyFlags(false, faultResetInFlight_.load(std::memory_order_acquire));
                    }
                    detail::reportModuleStatus(
                        shell_,
                        res.ok() ? QCoreApplication::translate("CtStudio", "Both X-ray sources confirmed beam-off")
                                 : QString::fromUtf8(res.error.message.c_str()),
                        !res.ok());
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceModule::triggerAsyncFaultReset() {
    if (!runtime_) return;
    if (faultResetInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (safetyBanner_) {
        safetyBanner_->setBusyFlags(beamOffInFlight_.load(std::memory_order_acquire), true);
    }
    if (faultResetWorker_.joinable()) {
        faultResetWorker_.join();
    }
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    faultResetWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().resetDeviceFaultsAndRecover();
        faultResetInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (safetyBanner_) {
                        safetyBanner_->setBusyFlags(beamOffInFlight_.load(std::memory_order_acquire), false);
                    }
                    detail::reportModuleStatus(
                        shell_,
                        res.ok() ? QCoreApplication::translate("CtStudio", "Hardware fault reset completed")
                                 : QString::fromUtf8(res.error.message.c_str()),
                        !res.ok());
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceModule::openAccountLoginDialog() {
    if (!runtime_) return;
    ui::LoginDialog dlg(&runtime_->auth(), false, shell_.window());
    if (dlg.exec() == QDialog::Accepted) {
        const QString uid = QString::fromStdString(runtime_->auth().currentUserId());
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Active account switched to %1").arg(uid));
        refreshPanelsAndLiveStream(nullptr, true);
    }
}

void DeviceModule::lockAuthSession() {
    if (!runtime_) return;
    runtime_->auth().lockSession();
    detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Session locked: privileged controls disabled"));
    refreshPanelsAndLiveStream(nullptr, true);
}

void DeviceModule::refreshPanelsAndLiveStream(workbench::WorkbenchContext *context,
                                              bool forceDevicePanels) {
    if (!runtime_) return;
    if (runtime_->auth().checkIdleTimeout()) {
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "Session idle timeout reached; automatically locked to Operator role"));
    }
    if (aeos_) aeos_->refreshFromRuntime();
    if (varex4343_ && varex4343_->isVisible()) varex4343_->refreshFromRuntime();
    if (xrayWorx_ && xrayWorx_->isVisible()) xrayWorx_->refreshFromRuntime();
    if (runtime_->devices().isSessionLocked() &&
        runtime_->acquisition().autoExposure().active()) {
        runtime_->acquisition().autoExposure().cancel(
            QCoreApplication::translate("CtStudio", "Session locked"));
    }
    const bool directBusy = runtime_->detectorDirect().isActive() ||
                            runtime_->d4343().snapshot().calibrating ||
                            runtime_->s300().snapshot().maintenanceActive;
    const bool busy = runtime_->acquisition().isRunningOrPaused() ||
                      directBusy || switchingInFlight_.load();

    if (pollTimer_) {
        const bool plcMotion=runtime_->devices().motion() && runtime_->devices().motion()->snapshot().plcSafety.configured;
        const int targetInterval = busy ? 50 : (plcMotion ? 100 : 400);
        if (pollTimer_->interval() != targetInterval) {
            pollTimer_->setInterval(targetInterval);
        }
    }

    const bool refreshTelemetry = (context != nullptr) || !busy || ((telemetryDivider_++ % 4) == 0);
    if (refreshTelemetry) {
        detail::updateHardwareStatusPills(shell_, *runtime_);
        if (runtime_->acquisition().isRunningOrPaused()) {
            const auto sum = runtime_->acquisition().activeRunSummary();
            int pct = -1;
            QString detail;
            const auto exposure = runtime_->acquisition().autoExposure().snapshot();
            const bool exposureActive = runtime_->acquisition().autoExposure().active();
            if (sum.has_value() && sum->counts.plannedSamples > 0) {
                pct = static_cast<int>(std::min<std::uint64_t>(
                    100, (sum->counts.persistedSamples * 100) / sum->counts.plannedSamples));
                detail = QStringLiteral("%1/%2")
                             .arg(sum->counts.persistedSamples)
                             .arg(sum->counts.plannedSamples);
            }
            if (activeScanTaskId_ == 0) {
                if (exposureActive) {
                    pct = exposure.progress;
                    detail = exposure.message;
                }
                activeScanTaskId_ = shell_.beginTask(
                    exposureActive ? QCoreApplication::translate("CtStudio", "Exposure Optimization")
                                   : QCoreApplication::translate("CtStudio", "Image Acquisition"), pct, [this]() {
                        if (runtime_) {
                            runtime_->acquisition().requestStopOrAbort("Operator stopped acquisition via status progress bar");
                        }
                    });
            }
            if (exposureActive) {
                pct = exposure.progress;
                detail = exposure.message;
            }
            shell_.updateTask(activeScanTaskId_, pct, detail);
        } else if (activeScanTaskId_ != 0) {
            shell_.finishTask(activeScanTaskId_);
            activeScanTaskId_ = 0;
        }
        if (source_ && source_->isVisible()) source_->refreshFromRuntime();
        if (context || forceDevicePanels || busy || runtime_->acquisition().autoExposure().active() ||
            AppSettings::instance().autoRefreshDevicePanels()) {
            if (detector_ && detector_->isVisible()) detector_->refreshFromRuntime();
        }
        if (motion_ && motion_->isVisible()) motion_->refreshFromRuntime();
        if (scan_ && scan_->isVisible()) scan_->refreshFromRuntime();
        if (safetyBanner_) safetyBanner_->refreshFromRuntime();
    }

    std::optional<acq::PreviewImagePacket> latest;
    while (auto pkt = runtime_->acquisition().takeLatestPreview()) {
        latest = std::move(pkt);
    }
    if (latest.has_value() && latest->pixels && !latest->pixels->empty() &&
        latest->width > 0 && latest->height > 0) {
        const QString liveId = QStringLiteral("image.live");
        const QString liveTitle = QCoreApplication::translate("CtStudio", "Live Stream · %1")
                                      .arg(QString::fromLatin1(acq::toString(latest->pair)));
        if (!shell_.documentWidget(liveId)) {
            shell_.openDocument(QStringLiteral("ct.image"), liveId, liveTitle,
                                {{QStringLiteral("id"), liveId}});
        }
        if (auto *liveWindow = dynamic_cast<ImageWindow *>(shell_.documentWidget(liveId))) {
            imaging::LivePreviewInput liveIn;
            liveIn.rawBuffer = imaging::ImageBuffer::wrapMono16Owner(
                latest->width, latest->height, latest->validBits, latest->pixels,
                imaging::IntensitySemantics::RawDetectorCounts);
            liveIn.identity.runId = latest->runId;
            liveIn.identity.pairId = static_cast<int>(latest->pair);
            liveIn.identity.epoch = latest->epoch;
            liveIn.identity.sampleSequence = latest->sampleSequence;
            liveIn.identity.positionOrAngle = latest->positionOrAngle;
            liveIn.streamTitle = liveTitle;
            const QString rawCap = QString::fromUtf8(latest->caption.c_str());
            const int sliceIdx = rawCap.indexOf(QStringLiteral(" (Slice "));
            const int dotIdx = rawCap.indexOf(QStringLiteral(" · "));
            if (sliceIdx > 0) {
                liveIn.streamMeta =
                    QCoreApplication::translate("CtDynamic", rawCap.left(sliceIdx).toUtf8().constData()) +
                    rawCap.mid(sliceIdx);
            } else if (dotIdx > 0) {
                liveIn.streamMeta =
                    QCoreApplication::translate("CtDynamic", rawCap.left(dotIdx).toUtf8().constData()) +
                    rawCap.mid(dotIdx);
            } else {
                liveIn.streamMeta = QCoreApplication::translate("CtDynamic", latest->caption.c_str());
            }
            liveWindow->submitLiveStreamPacket(std::move(liveIn));
        }
    }
}

void DeviceModule::registerWith(workbench::WorkbenchContext &context) {
    safetyBanner_ = new SafetyStatusBanner(runtime_);
    safetyBanner_->onRequestBeamOff = [this]() { triggerAsyncBeamOff(); };
    safetyBanner_->onRequestFaultReset = [this]() { triggerAsyncFaultReset(); };
    safetyBanner_->onRequestSwitchAccount = [this]() { openAccountLoginDialog(); };
    safetyBanner_->onRequestLockSession = [this]() { lockAuthSession(); };
    shell_.setTitleBarRightWidget(safetyBanner_);

    source_ = new SourceControlPanel(runtime_);
    detector_ = new DetectorAuxPanel(runtime_);
    motion_ = new MotionControlPanel(runtime_);
    scan_ = new ScanRecipePanel(runtime_);

    const auto feedback = [this](const QString &msg, bool err) {
        detail::reportModuleStatus(shell_, msg, err);
    };
    source_->onStatusFeedback = feedback;
    source_->onOpenS300Center = [this]() { openXRayWorXDialog(0); };
    detector_->onStatusFeedback = feedback;
    detector_->onOpenVarexCenter = [this]() { openVarex4343Dialog(0); };
    motion_->onStatusFeedback = feedback;
    scan_->onStatusFeedback = feedback;

    source_->onRequestPairSwitch = [this](acq::PairId target) -> bool {
        if (!runtime_) return false;
        if (switchingInFlight_.load()) {
            detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Pair switching in progress, please wait..."), true);
            return false;
        }
        if (runtime_->acquisition().isRunningOrPaused()) {
            const auto ans = QMessageBox::question(
                shell_.window(),
                QCoreApplication::translate("CtStudio", "Confirm Pair Switch"),
                QCoreApplication::translate("CtStudio", "An acquisition task is currently running.\n"
                               "Before switching pairs, the active task must stop, both sources beam off, and all axes halt.\n"
                               "Stop safely and switch to %1 now?")
                    .arg(QString::fromLatin1(acq::toString(target))));
            if (ans != QMessageBox::Yes) {
                detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Pair switch canceled; current task continues"));
                return false;
            }
        }
        if (switchWorker_.joinable()) {
            switchWorker_.join();
        }
        switchingInFlight_ = true;
        if (source_) source_->setEnabled(false);
        if (scan_) scan_->setEnabled(false);
        detail::reportModuleStatus(
            shell_, QCoreApplication::translate("CtStudio", "Safely stopping devices and switching to %1...")
                        .arg(QString::fromLatin1(acq::toString(target))));

        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        switchWorker_ = std::thread([this, alive, rt, target]() {
            const auto res = rt->devices().requestSwitchPair(target, true);
            switchingInFlight_ = false;
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, target, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        if (source_) source_->setEnabled(true);
                        if (scan_) scan_->setEnabled(true);
                        detail::reportModuleStatus(
                            shell_,
                            res.ok()
                                ? QCoreApplication::translate("CtStudio", "Switched to operating pair %1")
                                      .arg(QString::fromLatin1(acq::toString(target)))
                                : QString::fromUtf8(res.error.message.c_str()),
                            !res.ok());
                        refreshPanelsAndLiveStream(nullptr, true);
                    },
                    Qt::QueuedConnection);
            }
        });
        return true;
    };

    const QString pDevice = QCoreApplication::translate("CtStudio", "Acquisition");
    const QString idDevice = QString::fromLatin1(pages::kDevice);
    const QString grpDock = QCoreApplication::translate("CtStudio", "Dock Panels");
    const QString grpAcqSafety = QCoreApplication::translate("CtStudio", "Safety & Status");

    auto *exposureAction = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Optimize"),
        QStringLiteral("scan_dash"));
    QObject::connect(exposureAction, &QAction::triggered, shell_.window(), [this]() {
        if (!aeos_) {
            aeos_ = new AutoExposureDialog(runtime_, shell_.window());
            aeos_->onParametersApplied = [this](const auto &profile, const auto &candidate) {
                if (scan_) scan_->setExposureParameters(profile, candidate);
            };
        }
        aeos_->refreshFromRuntime();
        aeos_->show();
        aeos_->raise();
        aeos_->activateWindow();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.aeos"), exposureAction,
        {pDevice, QCoreApplication::translate("CtStudio", "AEOS"), CommandSize::Large, {}, idDevice});

    registered_ &= context.addPanel(QStringLiteral("panel.source"),
        QCoreApplication::translate("CtStudio", "X-Ray Source"),
        source_, {DockLocation::Right, QStringLiteral("device"), 388, 220});
    registered_ &= context.addPanel(QStringLiteral("panel.detector"),
        QCoreApplication::translate("CtStudio", "Detector"),
        detector_, {DockLocation::Right, QStringLiteral("device"), 388, 220});
    registered_ &= context.addPanel(QStringLiteral("panel.motion"),
        QCoreApplication::translate("CtStudio", "Motion Control"),
        motion_, {DockLocation::Right, QStringLiteral("device"), 388, 240});
    registered_ &= context.addPanel(QStringLiteral("panel.scan"),
        QCoreApplication::translate("CtStudio", "Scan Recipe"),
        scan_, {DockLocation::Right, QStringLiteral("device"), 388, 240});

    for (const auto &item : {std::pair{QStringLiteral("panel.source"), QCoreApplication::translate("CtStudio", "X-Ray Source")},
                             std::pair{QStringLiteral("panel.detector"), QCoreApplication::translate("CtStudio", "Detector")},
                             std::pair{QStringLiteral("panel.motion"), QCoreApplication::translate("CtStudio", "Motion Control")},
                             std::pair{QStringLiteral("panel.scan"), QCoreApplication::translate("CtStudio", "Scan Recipe")}}) {
        auto *toggle = detail::makeModuleAction(shell_.window(), item.second, QStringLiteral("panel_right"));
        QObject::connect(toggle, &QAction::triggered, shell_.window(),
            [this, id = item.first]() {
                shell_.setPanelVisible(id, !shell_.isPanelVisible(id));
            });
        registered_ &= context.addCommand(QStringLiteral("ct.device.") + item.first,
            toggle, {QCoreApplication::translate("CtStudio", "Workspace"), grpDock, CommandSize::Small, {}, QString::fromLatin1(pages::kWorkspace)});
    }

    auto *refresh = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Refresh Panels"), QStringLiteral("arrow_sync"),
        QKeySequence(QStringLiteral("F5")));
    QObject::connect(refresh, &QAction::triggered, shell_.window(), [this]() {
        if (source_) source_->refreshFromRuntime();
        if (detector_) detector_->refreshFromRuntime();
        if (motion_) motion_->refreshFromRuntime();
        if (scan_) scan_->refreshFromRuntime();
        refreshPanelsAndLiveStream();
        detail::reportModuleStatus(shell_, QCoreApplication::translate("CtStudio", "Devices and interlock status refreshed"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.device.refresh"), refresh,
        {pDevice, QCoreApplication::translate("CtStudio", "Devices"), CommandSize::Small, {}, idDevice});

    auto *varexAction = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Varex 4343HE"),
        QStringLiteral("wrench"));
    QObject::connect(varexAction, &QAction::triggered, shell_.window(), [this]() {
        openVarex4343Dialog(0);
    });
    registered_ &= context.addCommand(QStringLiteral("ct.device.varex4343"), varexAction,
        {pDevice, QCoreApplication::translate("CtStudio", "Devices"), CommandSize::Large, {}, idDevice});

    auto *s300Action = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "X-RAY WorX S300"),
        QStringLiteral("flash"));
    QObject::connect(s300Action, &QAction::triggered, shell_.window(), [this]() {
        openXRayWorXDialog(0);
    });
    registered_ &= context.addCommand(QStringLiteral("ct.device.s300"), s300Action,
        {pDevice, QCoreApplication::translate("CtStudio", "Devices"), CommandSize::Large, {}, idDevice});

    auto *startScan = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Start Scan"), QStringLiteral("play"),
        QKeySequence(QStringLiteral("F9")));
    QObject::connect(startScan, &QAction::triggered, shell_.window(), [this]() {
        if (!runtime_ || !scan_) return;
        std::string runId;
        const auto res = runtime_->acquisition().startRun(scan_->buildRecipeFromUi(), &runId);
        detail::reportModuleStatus(
            shell_,
            res.ok() ? QCoreApplication::translate("CtStudio", "Started acquisition run %1").arg(QString::fromUtf8(runId.c_str()))
                     : QString::fromUtf8(res.error.message.c_str()),
            !res.ok());
        refreshPanelsAndLiveStream();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.start"), startScan,
        {pDevice, QCoreApplication::translate("CtStudio", "Scan Control"), CommandSize::Large, {}, idDevice});

    auto *stopScan = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Stop Scan"), QStringLiteral("stop"),
        QKeySequence(QStringLiteral("Shift+F9")));
    QObject::connect(stopScan, &QAction::triggered, shell_.window(), [this]() {
        if (!runtime_) return;
        const auto res = runtime_->acquisition().requestStopOrAbort("Ribbon stop command");
        detail::reportModuleStatus(
            shell_,
            res.ok() ? QCoreApplication::translate("CtStudio", "Safety stop request sent")
                     : QString::fromUtf8(res.error.message.c_str()),
            !res.ok());
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.stop"), stopScan,
        {pDevice, QCoreApplication::translate("CtStudio", "Scan Control"), CommandSize::Large, {}, idDevice});

    auto *beamOff = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Emergency Beam Off"), QStringLiteral("stop"),
        QKeySequence(QStringLiteral("F12")));
    QObject::connect(beamOff, &QAction::triggered, shell_.window(), [this]() {
        triggerAsyncBeamOff();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.beamoff"), beamOff,
        {pDevice, grpAcqSafety, CommandSize::Small, {}, idDevice});

    auto *switchAccount = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Switch Account"), QStringLiteral("person_swap"));
    QObject::connect(switchAccount, &QAction::triggered, shell_.window(), [this]() {
        openAccountLoginDialog();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.auth.login"), switchAccount,
        {pDevice, grpAcqSafety, CommandSize::Small, {}, idDevice});

    auto *lockSession = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Lock Session"), QStringLiteral("lock_closed"));
    QObject::connect(lockSession, &QAction::triggered, shell_.window(), [this]() {
        lockAuthSession();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.auth.lock"), lockSession,
        {pDevice, grpAcqSafety, CommandSize::Small, {}, idDevice});

    shell_.setStatusFieldVisible(QStringLiteral("product"), true);
    detail::updateHardwareStatusPills(shell_, *runtime_);

    pollTimer_ = new QTimer(shell_.window());
    pollTimer_->setInterval(400);
    QObject::connect(pollTimer_, &QTimer::timeout, shell_.window(), [this]() {
        refreshPanelsAndLiveStream();
    });
    pollTimer_->start();

    if (auto *app = QCoreApplication::instance(); app && !userActivityFilter_) {
        auto *filter = new UserActivityEventFilter(runtime_, shell_.window());
        app->installEventFilter(filter);
        userActivityFilter_ = filter;
    }

    auto aliveWake = alive_;
    auto wakeUi = [this, aliveWake]() {
        if (!aliveWake->load(std::memory_order_acquire)) return;
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, aliveWake]() {
                    if (!aliveWake->load(std::memory_order_acquire)) return;
                    telemetryDivider_ = 0;
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    };
    runtime_->acquisition().setStateChangedCallback(wakeUi);
    runtime_->detectorDirect().setStateChangedCallback(wakeUi);
}

} // namespace ct
