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

bool AppShutdownCoordinator::hasLiveBackgroundWorkers() const {
    for (const auto &slot : workers_) {
        if (!slot.finished || !slot.finished->load(std::memory_order_acquire)) {
            return true;
        }
    }
    return false;
}

std::vector<AppShutdownCoordinator::PrecheckSnapshot::DocEntry>
AppShutdownCoordinator::captureDocumentSnapshot() const {
    std::vector<PrecheckSnapshot::DocEntry> docs;
    if (images_) {
        const auto docTokens = images_->captureDocumentExitSnapshotTokens();
        docs.reserve(docTokens.size());
        for (const auto &t : docTokens) {
            docs.push_back({t.documentId, t.instanceId, t.contentVersion,
                            t.workingBufferId, t.dirty, t.liveStream});
        }
    }
    return docs;
}

AppShutdownCoordinator::PrecheckSnapshot::SaveEntry
AppShutdownCoordinator::captureSaveQueueSnapshot() const {
    auto &svc = saveService_ ? *saveService_ : acq::ImageSaveService::instance();
    const auto st = svc.stats();
    return {static_cast<std::uint64_t>(st.submittedSeq),
            static_cast<std::uint64_t>(st.failures)};
}

bool AppShutdownCoordinator::hasPrecheckDriftSinceConfirmation() const {
    if (confirmedPrecheckSnapshot_.documentsCaptured &&
        captureDocumentSnapshot() != confirmedPrecheckSnapshot_.documents) {
        return true;
    }
    if (confirmedPrecheckSnapshot_.saveCaptured) {
        const auto currentSave = captureSaveQueueSnapshot();
        if (currentSave.submittedSeq > confirmedPrecheckSnapshot_.save.submittedSeq ||
            currentSave.failures > confirmedPrecheckSnapshot_.save.failures) {
            return true;
        }
    }
    return false;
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
        // Round 6 P0: Capture authoritative per-subsystem stop truth directly from
        // DeviceManager::emergencyStopAllDetailed() so multi-device failures (e.g. beam-off
        // unconfirmed + mid-session PLC disconnected) NEVER misreport an unconfirmed or
        // disconnected subsystem as confirmed stopped!
        const auto stopSummary = runtime_.devices().emergencyStopAllDetailed("Operator closed CTStudio");
        ExitHardwareStopReport report;
        report.emergencyStopResult = stopSummary.overall;
        report.beamOffResult = stopSummary.beamOffResult;
        report.motionStopResult = stopSummary.motionStopResult;
        report.detectorStopResult = stopSummary.detectorStopResult;

        if (stopSummary.ok()) {
            if (runtime_.s300().snapshot().maintenanceActive) {
                (void)runtime_.devices().cancelSourceMaintenance(acq::SourceId::S300);
            }
        } else {
            // Round 5 P1 + Round 6 P0: Deliver immediate safety alert using authoritative
            // per-subsystem results BEFORE any follow-up hardware retry RPCs so a hung 2nd RPC
            // can NEVER delay alerting!
            ExitHardwareStopReport earlyReport = report;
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
    requestDocumentPrecheck_ = std::move(requestDocumentPrecheck);
    drainSaveQueue_ = std::move(drainSaveQueue);
    showSafetyAlert_ = std::move(showSafetyAlert);
    finishExit_ = std::move(finishExit);
    onCanceled_ = std::move(onCanceled);
    drainImageRuntime_ = drainImageRuntime;
    discardRequested_ = false;
    deferredVerifiedExitPending_ = false;
    deferredVerifiedReport_.reset();
    confirmedPrecheckSnapshot_ = PrecheckSnapshot{};
    exitIntent_.store(ExitIntent::Prompting, std::memory_order_release);

    // P0-1: Always activate shutdownGate and start independent hardware safety stop BEFORE
    // document precheck (UnsavedDocumentsDialog) and BEFORE save-queue draining!
    startHardwareStopIfNeeded(wasRunning);
    runPromptSequenceOnUiThread(attemptGen);
}

void AppShutdownCoordinator::runPromptSequenceOnUiThread(std::uint64_t attemptGen) {
    auto alive = alive_;
    auto continueAfterDocPrecheck = [this, alive, attemptGen](bool proceed) {
        if (!alive->load(std::memory_order_acquire)) return;
        if (attemptGen != exitAttemptGen_) return;
        if (exitIntent_.load(std::memory_order_acquire) != ExitIntent::Prompting) return;

        if (!proceed) {
            handleExitCanceledOnUiThread();
            return;
        }

        // Round 8 P1: Capture confirmed open documents & content versions IMMEDIATELY after
        // document precheck succeeds and BEFORE drainSaveQueue_() runs a nested event loop,
        // so any async memory result image created while drainSaveQueue_() is open is detected
        // and re-prechecked before irreversible cleanup!
        confirmedPrecheckSnapshot_.documents = captureDocumentSnapshot();
        confirmedPrecheckSnapshot_.documentsCaptured = true;

        // Step 3: Process save-queue confirmation while hardware stop is already running/done.
        // P1-1: Record discard choice only — NEVER call discardOnExit() or discard transient
        // memory docs until hardware stop is confirmed safe!
        bool discard = false;
        const bool drained = drainSaveQueue_ ? drainSaveQueue_(discard) : true;
        if (!alive->load(std::memory_order_acquire) || attemptGen != exitAttemptGen_) return;

        if (!drained) {
            handleExitCanceledOnUiThread();
            return;
        }

        // Round 8: Update ONLY the save-queue monotonic submission sequence / failure snapshot
        // after save-queue confirmation (never overwriting the confirmed documents snapshot!).
        discardRequested_ = discard;
        confirmedPrecheckSnapshot_.save = captureSaveQueueSnapshot();
        confirmedPrecheckSnapshot_.saveCaptured = true;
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

    if (requestDocumentPrecheck_) {
        requestDocumentPrecheck_(std::move(continueAfterDocPrecheck));
    } else {
        continueAfterDocPrecheck(true);
    }
}

void AppShutdownCoordinator::handleExitCanceledOnUiThread() {
    exitIntent_.store(ExitIntent::None, std::memory_order_release);
    discardRequested_ = false;
    deferredVerifiedExitPending_ = false;
    deferredVerifiedReport_.reset();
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
        // Stale winding-down completion from an earlier generation: reap finished threads only,
        // NEVER re-alert and NEVER interfere with an active retry generation!
        // Round 6 P1 + Round 7 P1: If the newer generation already confirmed safe stop and was
        // deferring irreversible cleanup/close until all earlier workers exited, verify that NO
        // new unsaved documents, pixel edits, or save-queue jobs appeared while waiting before
        // committing; if anything changed, re-run precheck and allow the operator to cancel!
        reapFinishedWorkersNonBlocking();
        if (deferredVerifiedExitPending_ && !hasLiveBackgroundWorkers()) {
            deferredVerifiedExitPending_ = false;
            auto verifiedReport = std::move(deferredVerifiedReport_);
            deferredVerifiedReport_.reset();
            if (verifiedReport.has_value()) {
                finalizeStopReportOnUiThread(*verifiedReport);
            } else {
                commitVerifiedExitOnUiThread();
            }
        }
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

    reapFinishedWorkersNonBlocking();
    if (hasLiveBackgroundWorkers()) {
        // Round 6 P1 + Round 7 P1: An earlier winding-down stop worker is still alive! Keep the UI
        // responsive and defer irreversible discardOnExit() / transient cleanup / window close until
        // every earlier background stop worker exits (and re-check documents/save-queue before commit).
        deferredVerifiedExitPending_ = true;
        deferredVerifiedReport_ = report;
        if (winGuard_) {
            winGuard_->setEnabled(true);
        }
        return;
    }

    // Round 7 P1 + Round 8 P1: Before committing irreversible discardOnExit() / transient document
    // cleanup / close, verify that open documents/versions (captured BEFORE drainSaveQueue_) and
    // save-queue monotonic submittedSeq/failures (captured AFTER drainSaveQueue_) have NOT drifted!
    if (hasPrecheckDriftSinceConfirmation()) {
        pendingReport_ = report;
        const std::uint64_t retryGen = ++exitAttemptGen_;
        exitIntent_.store(ExitIntent::Prompting, std::memory_order_release);
        discardRequested_ = false;
        if (winGuard_) {
            winGuard_->setEnabled(true);
        }
        if (!requestDocumentPrecheck_ && images_) {
            requestDocumentPrecheck_ = [this](std::function<void(bool)> done) {
                if (images_) {
                    images_->requestApplicationExitPrecheck(std::move(done));
                } else if (done) {
                    done(true);
                }
            };
        }
        runPromptSequenceOnUiThread(retryGen);
        return;
    }

    commitVerifiedExitOnUiThread();
}

void AppShutdownCoordinator::commitVerifiedExitOnUiThread() {
    exitIntent_.store(ExitIntent::Finalizing, std::memory_order_release);

    // P1-1: Commit irreversible save-queue discard and transient memory doc cleanup strictly
    // ONCE and ONLY AFTER hardware stop feedback confirms beam-off, detector-stop, motion-stop,
    // AND every background stop worker has cleanly exited!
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
