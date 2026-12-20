#include "modules/AppShutdownCoordinator.h"

#include "CtModules.h"
#include "acquisition/AcquisitionRuntime.h"
#include "acquisition/ImageSaveService.h"
#include "imaging/ImageProcessingRuntime.h"

#include <workbench/WorkbenchShell.h>

#include <QCoreApplication>
#include <QMetaObject>
#include <QWidget>

#include <algorithm>
#include <chrono>

namespace ct {

AppShutdownCoordinator::AppShutdownCoordinator(acq::AcquisitionRuntime &runtime,
                                               DeviceModule *devices,
                                               ImageModule *images,
                                               acq::ImageSaveService *saveService)
    : runtime_(runtime), devices_(devices), images_(images), saveService_(saveService) {}

AppShutdownCoordinator::~AppShutdownCoordinator() {
    alive_->store(false, std::memory_order_release);
    waitForBackgroundWorkers();
}

void AppShutdownCoordinator::reapFinishedWorkersNonBlocking() {
    auto it = workers_.begin();
    while (it != workers_.end()) {
        if (it->finished && it->finished->load(std::memory_order_acquire)) {
            if (it->thread.joinable() && it->thread.get_id() != std::this_thread::get_id()) {
                it->thread.join();
            }
            it = workers_.erase(it);
        } else {
            ++it;
        }
    }
}

void AppShutdownCoordinator::waitForBackgroundWorkers() {
    for (auto &slot : workers_) {
        if (slot.thread.joinable() && slot.thread.get_id() != std::this_thread::get_id()) {
            slot.thread.join();
        }
    }
    workers_.clear();
}

bool AppShutdownCoordinator::handleShellClose(workbench::WorkbenchShell &shell,
                                              ShellCloseCallbacks callbacks) {
    if (shutdownVerified_.load(std::memory_order_acquire)) {
        return true;
    }
    if (isShutdownInFlight()) {
        return false;
    }

    const bool wasRunning = runtime_.acquisition().isRunningOrPaused() ||
                            runtime_.detectorDirect().isActive();
    // Skip redundant exit confirmation ONLY when an undecided stop from an immediately-preceding
    // canceled close is still running (NOT when a prior stop already failed and is winding down).
    if (callbacks.confirmExit &&
        hwStopPhase_.load(std::memory_order_acquire) != HwStopPhase::Running) {
        if (!callbacks.confirmExit(wasRunning)) {
            if (callbacks.onCanceled) callbacks.onCanceled();
            return false;
        }
    }

    if (callbacks.onStoppingMessage) {
        callbacks.onStoppingMessage();
    }

    beginExit(
        shell.window(),
        wasRunning,
        [&shell](std::function<void(bool)> done) {
            shell.requestClosePrecheck(
                shell.documentIds(),
                workbench::DocumentCloseReason::ApplicationExit,
                std::move(done));
        },
        std::move(callbacks.drainSaveQueue),
        std::move(callbacks.showSafetyAlert),
        std::move(callbacks.finishExit),
        std::move(callbacks.onCanceled),
        callbacks.drainImageRuntime);
    return false;
}

void AppShutdownCoordinator::beginExit(QWidget *window,
                                       bool wasRunning,
                                       DrainSaveQueueFn drainSaveQueue,
                                       ShowSafetyAlertFn showSafetyAlert,
                                       FinishExitFn finishExit,
                                       OnCanceledFn onCanceled,
                                       bool drainImageRuntime) {
    beginExit(window, wasRunning, RequestDocumentPrecheckFn{},
              std::move(drainSaveQueue), std::move(showSafetyAlert),
              std::move(finishExit), std::move(onCanceled), drainImageRuntime);
}

void AppShutdownCoordinator::startHardwareStopIfNeeded(bool wasRunning) {
    // Step 1 (Round 2 P0-1 / P0-2): Immediately block all new leases / beam / motion starts
    // and issue non-blocking stop signals BEFORE any document or save-queue dialog!
    runtime_.devices().setShutdownGate(true);
    runtime_.acquisition().requestStopOrAbort("Operator closed CTStudio");
    runtime_.detectorDirect().requestStopAsync("Operator closed CTStudio",
                                               /*externalDetectorStop=*/true);

    reapFinishedWorkersNonBlocking();
    // Round 5 P1: Reuse an in-flight stop ONLY when its outcome is still undecided (Running)
    // or a confirmed pendingReport_ is waiting. If a prior stop already failed and alerted
    // (FailedWindingDown), start a brand-new independent stopGen so old winding-down results
    // can NEVER re-alert or abort the new retry attempt!
    if (hwStopPhase_.load(std::memory_order_acquire) == HwStopPhase::Running ||
        pendingReport_.has_value()) {
        // Reuse the in-flight hardware stop without blocking UI on join() or sending duplicate RPCs!
        return;
    }

    const std::uint64_t stopGen = ++hwStopGen_;
    hwStopPhase_.store(HwStopPhase::Running, std::memory_order_release);
    hwStopStarted_.store(true, std::memory_order_release);

    auto alive = alive_;
    const auto acqTimeout = acquisitionWaitTimeout_;
    const auto detTimeout = detectorDirectWaitTimeout_;
    WorkerSlot slot;
    auto finishedFlag = slot.finished;
    slot.thread = std::thread([this, alive, finishedFlag, stopGen, wasRunning, acqTimeout, detTimeout]() {
        ExitHardwareStopReport report;
        report.emergencyStopResult = runtime_.devices().emergencyStopAll("Operator closed CTStudio");
        if (report.emergencyStopResult.ok()) {
            report.beamOffResult = acq::CommandResult::success();
            report.motionStopResult = acq::CommandResult::success();
            if (runtime_.s300().snapshot().maintenanceActive) {
                (void)runtime_.devices().cancelSourceMaintenance(acq::SourceId::S300);
            }
        } else {
            // Round 5 P1: Build immediate diagnostic report from non-blocking read-only snapshots
            // and deliver the safety alert BEFORE any follow-up hardware retry (manualXRayOffAll /
            // stopAllMotion / cancelSourceMaintenance) so a hung 2nd RPC can NEVER delay alerting!
            ExitHardwareStopReport earlyReport;
            earlyReport.emergencyStopResult = report.emergencyStopResult;
            const auto s300Snap = runtime_.s300().snapshot();
            const auto s600Snap = runtime_.s600().snapshot();
            const auto motSnap = runtime_.motionAdapter().snapshot();
            const bool sourceUnconfirmed =
                (s300Snap.connection != acq::ConnectionState::Disconnected && !s300Snap.confirmedXRayOff()) ||
                (s600Snap.connection != acq::ConnectionState::Disconnected && !s600Snap.confirmedXRayOff()) ||
                report.emergencyStopResult.error.deviceId == "S300" ||
                report.emergencyStopResult.error.deviceId == "S600" ||
                report.emergencyStopResult.error.deviceId == "ALL_SOURCES";
            const bool motionUnconfirmed =
                (motSnap.connection == acq::ConnectionState::Connected &&
                 (motSnap.quality != acq::DataQuality::Fresh || !motSnap.allAxesStopped())) ||
                report.emergencyStopResult.error.deviceId == "MOTION";
            if (sourceUnconfirmed) {
                earlyReport.beamOffResult = report.emergencyStopResult;
            }
            if (motionUnconfirmed) {
                earlyReport.motionStopResult = report.emergencyStopResult;
            }
            if (runtime_.acquisition().isRunningOrPaused()) {
                earlyReport.acquisitionWorkerFinished = false;
            }
            if (runtime_.detectorDirect().isActive()) {
                earlyReport.detectorDirectWorkerFinished = false;
            }
            if (!earlyReport.workersFinishedOk()) {
                std::string detail;
                if (!earlyReport.acquisitionWorkerFinished) detail += "AcquisitionService";
                if (!earlyReport.detectorDirectWorkerFinished) {
                    if (!detail.empty()) detail += ", ";
                    detail += "DetectorDirectSession";
                }
                earlyReport.unfinishedTasksDetail = std::move(detail);
            }
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, stopGen, earlyReport = std::move(earlyReport)]() mutable {
                        if (!alive->load(std::memory_order_acquire)) return;
                        onEarlyHardwareFailureOnUiThread(stopGen, std::move(earlyReport));
                    },
                    Qt::QueuedConnection);
            }

            // Follow-up hardware stop retries for updated diagnostics (never blocks initial alert!)
            if (runtime_.s300().snapshot().maintenanceActive) {
                (void)runtime_.devices().cancelSourceMaintenance(acq::SourceId::S300);
            }
            report.beamOffResult = runtime_.devices().manualXRayOffAll();
            report.motionStopResult = runtime_.devices().stopAllMotion();
        }

        // Round 3 P1: Distinguish hardware stop confirmation from capture worker thread exit!
        // Never discard wait results: if AcquisitionService or DetectorDirectSession remains
        // active after timeout, block final cleanup/discard/exit and identify unfinished tasks.
        if (wasRunning || runtime_.acquisition().isRunningOrPaused()) {
            runtime_.acquisition().requestStopOrAbort("Operator closed CTStudio");
            const auto summary = runtime_.acquisition().waitForCurrentRun(acqTimeout);
            if (runtime_.acquisition().isRunningOrPaused() ||
                summary.state == acq::RunState::Running ||
                summary.state == acq::RunState::Paused ||
                summary.state == acq::RunState::Preparing) {
                report.acquisitionWorkerFinished = false;
            }
        }
        if (runtime_.detectorDirect().isActive()) {
            const bool idle = runtime_.detectorDirect().waitUntilIdle(detTimeout);
            if (!idle || runtime_.detectorDirect().isActive()) {
                report.detectorDirectWorkerFinished = false;
            }
        }
        if (!report.workersFinishedOk()) {
            std::string detail;
            if (!report.acquisitionWorkerFinished) {
                detail += "AcquisitionService";
            }
            if (!report.detectorDirectWorkerFinished) {
                if (!detail.empty()) detail += ", ";
                detail += "DetectorDirectSession";
            }
            report.unfinishedTasksDetail = std::move(detail);
        }

        finishedFlag->store(true, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, stopGen, report = std::move(report)]() mutable {
                    if (!alive->load(std::memory_order_acquire)) return;
                    onHardwareStopCompletedOnUiThread(stopGen, std::move(report));
                },
                Qt::QueuedConnection);
        }
    });
    workers_.push_back(std::move(slot));
}

void AppShutdownCoordinator::beginExit(QWidget *window,
                                       bool wasRunning,
                                       RequestDocumentPrecheckFn requestDocumentPrecheck,
                                       DrainSaveQueueFn drainSaveQueue,
                                       ShowSafetyAlertFn showSafetyAlert,
                                       FinishExitFn finishExit,
                                       OnCanceledFn onCanceled,
                                       bool drainImageRuntime) {
    if (shutdownVerified_.load(std::memory_order_acquire)) {
        if (finishExit) finishExit();
        return;
    }
    if (exitIntent_.load(std::memory_order_acquire) != ExitIntent::None) {
        return;
    }

    const std::uint64_t attemptGen = ++exitAttemptGen_;
    winGuard_ = window;
    showSafetyAlert_ = std::move(showSafetyAlert);
    finishExit_ = std::move(finishExit);
    onCanceled_ = std::move(onCanceled);
    drainImageRuntime_ = drainImageRuntime;
    discardRequested_ = false;
    exitIntent_.store(ExitIntent::Prompting, std::memory_order_release);

    // P0-1: Always activate shutdownGate and start independent hardware safety stop BEFORE
    // document precheck (UnsavedDocumentsDialog) and BEFORE save-queue draining!
    startHardwareStopIfNeeded(wasRunning);

    auto alive = alive_;
    auto continueAfterDocPrecheck = [this, alive, attemptGen,
                                     drainSaveQueue = std::move(drainSaveQueue)](bool proceed) mutable {
        if (!alive->load(std::memory_order_acquire)) return;
        if (attemptGen != exitAttemptGen_) return;
        if (exitIntent_.load(std::memory_order_acquire) != ExitIntent::Prompting) return;

        if (!proceed) {
            handleExitCanceledOnUiThread();
            return;
        }

        // Step 3: Process save-queue confirmation while hardware stop is already running/done.
        // P1-1: Record discard choice only — NEVER call discardOnExit() or discard transient
        // memory docs until hardware stop is confirmed safe!
        bool discard = false;
        const bool drained = drainSaveQueue ? drainSaveQueue(discard) : true;
        if (!alive->load(std::memory_order_acquire) || attemptGen != exitAttemptGen_) return;

        if (!drained) {
            handleExitCanceledOnUiThread();
            return;
        }

        discardRequested_ = discard;
        exitIntent_.store(ExitIntent::AwaitingStopConfirmation, std::memory_order_release);
        if (winGuard_) {
            winGuard_->setEnabled(false);
        }

        if (pendingReport_.has_value()) {
            ExitHardwareStopReport report = std::move(*pendingReport_);
            pendingReport_.reset();
            finalizeStopReportOnUiThread(report);
        }
    };

    if (requestDocumentPrecheck) {
        requestDocumentPrecheck(std::move(continueAfterDocPrecheck));
    } else {
        continueAfterDocPrecheck(true);
    }
}

void AppShutdownCoordinator::handleExitCanceledOnUiThread() {
    exitIntent_.store(ExitIntent::None, std::memory_order_release);
    discardRequested_ = false;
    if (onCanceled_) {
        onCanceled_();
    }

    // P0-2: Keep shutdownGate ACTIVE while hardware stop is still running!
    // Never drop gate early and never swallow hardware stop failures!
    if (hwStopPhase_.load(std::memory_order_acquire) != HwStopPhase::Idle) {
        return;
    }

    runtime_.devices().setShutdownGate(false);
    if (pendingReport_.has_value()) {
        ExitHardwareStopReport report = std::move(*pendingReport_);
        pendingReport_.reset();
        if (!report.ok() && showSafetyAlert_) {
            showSafetyAlert_(report);
        }
    }
}

void AppShutdownCoordinator::onEarlyHardwareFailureOnUiThread(std::uint64_t stopGen,
                                                              ExitHardwareStopReport report) {
    if (stopGen != hwStopGen_ || alertedStopGen_ == stopGen) {
        return;
    }
    alertedStopGen_ = stopGen;
    hwStopPhase_.store(HwStopPhase::FailedWindingDown, std::memory_order_release);
    // Immediately invalidate any open prompt/awaiting exit attempt so stale callbacks cannot
    // discard or close, re-enable window so operator can inspect alarms, and deliver alert NOW
    // while keeping shutdownGate active until background worker wait completes!
    ++exitAttemptGen_;
    exitIntent_.store(ExitIntent::None, std::memory_order_release);
    discardRequested_ = false;
    pendingReport_.reset();
    if (winGuard_) {
        winGuard_->setEnabled(true);
    }
    if (showSafetyAlert_) {
        showSafetyAlert_(report);
    }
}

void AppShutdownCoordinator::onHardwareStopCompletedOnUiThread(std::uint64_t stopGen,
                                                               ExitHardwareStopReport report) {
    if (stopGen != hwStopGen_) {
        // Stale winding-down completion from an earlier generation (e.g. a FailedWindingDown stop
        // superseded by a new independent retry generation): reap finished threads only, never
        // re-alert, never clear shutdownGate, and never interfere with the active generation!
        reapFinishedWorkersNonBlocking();
        return;
    }
    hwStopPhase_.store(HwStopPhase::Idle, std::memory_order_release);
    reapFinishedWorkersNonBlocking();

    const ExitIntent intent = exitIntent_.load(std::memory_order_acquire);
    if (alertedStopGen_ == stopGen) {
        // Early hardware failure alert was ALREADY delivered for this stopGen; simply release
        // shutdownGate now that worker wait has completed without duplicating the alert!
        runtime_.devices().setShutdownGate(false);
        return;
    }
    if (intent == ExitIntent::Prompting) {
        if (!report.ok()) {
            // Round 3 P0: Never defer hardware stop failure / worker timeout alerts behind an open
            // document-precheck or save-queue dialog! Immediately invalidate the old prompt attempt
            // so stale cancel/continue callbacks cannot discard, close, or trigger duplicate alerts.
            ++exitAttemptGen_;
            exitIntent_.store(ExitIntent::None, std::memory_order_release);
            discardRequested_ = false;
            pendingReport_.reset();
            runtime_.devices().setShutdownGate(false);
            if (showSafetyAlert_) {
                showSafetyAlert_(report);
            }
            return;
        }
        // Hardware stop AND worker drain succeeded while prompt is open: hold report and keep
        // shutdownGate active until the dialog resolves.
        pendingReport_ = std::move(report);
        return;
    }

    if (intent == ExitIntent::None) {
        // P0-2: Exit was canceled while hardware stop was in flight.
        // Release shutdownGate now that hardware stop has finished (FaultLocked remains active;
        // nothing auto-resumes; NEVER auto-close!), and STILL deliver failure alert if failed!
        runtime_.devices().setShutdownGate(false);
        if (!report.ok() && showSafetyAlert_) {
            showSafetyAlert_(report);
        }
        return;
    }

    if (intent == ExitIntent::AwaitingStopConfirmation) {
        finalizeStopReportOnUiThread(report);
    }
}

void AppShutdownCoordinator::finalizeStopReportOnUiThread(const ExitHardwareStopReport &report) {
    if (!report.ok()) {
        // Unsafe exit blocked: NEVER discard save service, NEVER set shutdownVerified=true,
        // NEVER close window. Keep monitoring, alarms, FaultLocked, and retry active!
        exitIntent_.store(ExitIntent::None, std::memory_order_release);
        discardRequested_ = false;
        runtime_.devices().setShutdownGate(false);
        if (winGuard_) {
            winGuard_->setEnabled(true);
        }
        if (showSafetyAlert_) {
            showSafetyAlert_(report);
        }
        return;
    }

    exitIntent_.store(ExitIntent::Finalizing, std::memory_order_release);

    // P1-1: Commit irreversible save-queue discard and transient memory doc cleanup strictly
    // ONCE and ONLY AFTER hardware stop feedback confirms beam-off, detector-stop, and motion-stop!
    if (discardRequested_ && !discardCommitted_.exchange(true, std::memory_order_acq_rel)) {
        auto &svc = saveService_ ? *saveService_ : acq::ImageSaveService::instance();
        svc.discardOnExit();
        discardCommitCount_.fetch_add(1, std::memory_order_acq_rel);
    }
    if (images_) {
        images_->discardTransientMemoryDocumentsForExit();
    }
    if (devices_) {
        devices_->prepareForShutdown();
    }

    auto alive = alive_;
    auto completeVerifiedExit = [this, alive]() {
        if (!alive->load(std::memory_order_acquire)) return;
        shutdownVerified_.store(true, std::memory_order_release);
        exitIntent_.store(ExitIntent::None, std::memory_order_release);
        if (winGuard_) {
            winGuard_->setEnabled(true);
        }
        if (finishExit_) {
            finishExit_();
        }
    };

    if (drainImageRuntime_ && winGuard_) {
        imaging::ImageProcessingRuntime::instance().beginShutdownAsync(
            winGuard_, std::move(completeVerifiedExit));
    } else {
        completeVerifiedExit();
    }
}

} // namespace ct
