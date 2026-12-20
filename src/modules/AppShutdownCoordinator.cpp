#include "modules/AppShutdownCoordinator.h"

#include "CtModules.h"
#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/ImageSaveService.h"
#include "imaging/ImageProcessingRuntime.h"

#include <QCoreApplication>
#include <QMetaObject>
#include <QPointer>
#include <QWidget>

#include <chrono>
#include <future>

namespace ct {

AppShutdownCoordinator::AppShutdownCoordinator(acq::AcquisitionRuntime &runtime,
                                               DeviceModule *devices,
                                               ImageModule *images)
    : runtime_(runtime), devices_(devices), images_(images) {}

AppShutdownCoordinator::~AppShutdownCoordinator() {
    alive_->store(false, std::memory_order_release);
    waitForBackgroundWorkers();
}

void AppShutdownCoordinator::waitForBackgroundWorkers() {
    if (finalizeWorker_.joinable() && finalizeWorker_.get_id() != std::this_thread::get_id()) {
        finalizeWorker_.join();
    }
    if (hwWorker_.joinable() && hwWorker_.get_id() != std::this_thread::get_id()) {
        hwWorker_.join();
    }
}

void AppShutdownCoordinator::beginExit(QWidget *window,
                                       bool wasRunning,
                                       DrainSaveQueueFn drainSaveQueue,
                                       ShowSafetyAlertFn showSafetyAlert,
                                       FinishExitFn finishExit,
                                       OnCanceledFn onCanceled,
                                       bool drainImageRuntime) {
    if (shutdownVerified_.load(std::memory_order_acquire)) {
        if (finishExit) finishExit();
        return;
    }
    if (shutdownInFlight_.exchange(true, std::memory_order_acq_rel)) {
        return;
    }
    waitForBackgroundWorkers();

    // Step 1 (P0-4): Immediately block all new leases / beam / motion starts BEFORE any UI save prompt!
    runtime_.devices().setShutdownGate(true);

    // Step 2 (P0-4): Immediately signal non-blocking stop on AcquisitionService & DetectorDirectSession
    // and launch independent hardware safety stop (X-ray OFF, detector stop, motion stop) on a background
    // thread so modal save dialogs or blocked/failing save queues can NEVER delay hardware safety stop!
    runtime_.acquisition().requestStopOrAbort("Operator closed CTStudio");
    runtime_.detectorDirect().requestStopAsync("Operator closed CTStudio", /*externalDetectorStop=*/true);
    hwStopStarted_.store(true, std::memory_order_release);

    auto reportPromise = std::make_shared<std::promise<ExitHardwareStopReport>>();
    std::shared_future<ExitHardwareStopReport> reportFuture = reportPromise->get_future().share();

    hwWorker_ = std::thread([this, wasRunning, reportPromise]() {
        ExitHardwareStopReport report;
        // Single authoritative parallel hardware stop across S300, S600, D4343, DLINE, Motion
        // plus automatic calibration cancellation.
        report.emergencyStopResult = runtime_.devices().emergencyStopAll("Operator closed CTStudio");
        if (runtime_.s300().snapshot().maintenanceActive) {
            (void)runtime_.devices().cancelSourceMaintenance(acq::SourceId::S300);
        }
        if (wasRunning || runtime_.acquisition().isRunningOrPaused()) {
            runtime_.acquisition().requestStopOrAbort("Operator closed CTStudio");
            (void)runtime_.acquisition().waitForCurrentRun(std::chrono::milliseconds(5000));
        }
        if (runtime_.detectorDirect().isActive()) {
            (void)runtime_.detectorDirect().waitUntilIdle(std::chrono::milliseconds(3000));
        }
        if (report.emergencyStopResult.ok()) {
            report.beamOffResult = acq::CommandResult::success();
            report.motionStopResult = acq::CommandResult::success();
        } else {
            // Capture per-subsystem beam-off and motion-stop status for clear operator diagnostics & retry.
            report.beamOffResult = runtime_.devices().manualXRayOffAll();
            report.motionStopResult = runtime_.devices().stopAllMotion();
        }
        reportPromise->set_value(std::move(report));
    });

    // Step 3 (P0-4): Now process save-queue draining / confirmation while hardware stop is ALREADY running.
    bool discard = false;
    const bool drained = drainSaveQueue ? drainSaveQueue(discard) : true;
    if (!drained) {
        // User canceled exit: release only the shutdown gate so the operator can inspect alarms and
        // explicitly recover/reset; NEVER auto-resume any stopped beam, motion, capture, or scan!
        runtime_.devices().setShutdownGate(false);
        shutdownInFlight_.store(false, std::memory_order_release);
        if (onCanceled) onCanceled();
        return;
    }

    if (discard) {
        acq::ImageSaveService::instance().discardOnExit();
    }
    if (images_) {
        images_->discardTransientMemoryDocumentsForExit();
    }

    QPointer<QWidget> winGuard(window);
    if (winGuard) {
        winGuard->setEnabled(false);
    }

    auto alive = alive_;
    finalizeWorker_ = std::thread([this, alive, winGuard, reportFuture, drainImageRuntime,
                                   showSafetyAlert = std::move(showSafetyAlert),
                                   finishExit = std::move(finishExit)]() mutable {
        const ExitHardwareStopReport report = reportFuture.get();
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, winGuard, report, drainImageRuntime,
                 showSafetyAlert = std::move(showSafetyAlert),
                 finishExit = std::move(finishExit)]() mutable {
                    if (!alive->load(std::memory_order_acquire)) return;

                    if (!report.ok()) {
                        // Legacy L831-850 fix: NEVER set shutdownVerified=true and NEVER close()
                        // when beam-off, motion-stop, or detector-stop confirmation failed!
                        // Keep live monitoring, alarms, FaultLocked, and retry capability active.
                        runtime_.devices().setShutdownGate(false);
                        shutdownInFlight_.store(false, std::memory_order_release);
                        if (winGuard) {
                            winGuard->setEnabled(true);
                        }
                        if (showSafetyAlert) {
                            showSafetyAlert(report);
                        }
                        return;
                    }

                    // Hardware safety stop confirmed! Now cleanly detach device polling and drain image pipeline.
                    if (devices_) {
                        devices_->prepareForShutdown();
                    }

                    auto completeVerifiedExit = [this, alive, winGuard,
                                                 finishExit = std::move(finishExit)]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        shutdownVerified_.store(true, std::memory_order_release);
                        shutdownInFlight_.store(false, std::memory_order_release);
                        if (winGuard) {
                            winGuard->setEnabled(true);
                        }
                        if (finishExit) {
                            finishExit();
                        }
                    };

                    if (drainImageRuntime && winGuard) {
                        imaging::ImageProcessingRuntime::instance().beginShutdownAsync(
                            winGuard, std::move(completeVerifiedExit));
                    } else {
                        completeVerifiedExit();
                    }
                },
                Qt::QueuedConnection);
        }
    });
}

} // namespace ct
