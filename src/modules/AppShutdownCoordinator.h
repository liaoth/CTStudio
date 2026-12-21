#pragma once

#include "acquisition/DomainTypes.h"

#include <QPointer>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <vector>

class QWidget;

namespace workbench {
class WorkbenchShell;
}

namespace ct {

namespace acq {
class AcquisitionRuntime;
class ImageSaveService;
}

class DeviceModule;
class ImageModule;

struct ExitHardwareStopReport {
    bool hardwareStoppedOk() const noexcept {
        return emergencyStopResult.ok() && beamOffResult.ok() &&
               motionStopResult.ok() && detectorStopResult.ok();
    }
    bool workersFinishedOk() const noexcept {
        return acquisitionWorkerFinished && detectorDirectWorkerFinished;
    }
    bool ok() const noexcept {
        return hardwareStoppedOk() && workersFinishedOk();
    }
    acq::CommandResult emergencyStopResult = acq::CommandResult::failed(
        acq::ErrorInfo::make(acq::ErrorCategory::Unknown, "SYSTEM", "emergencyStopAll",
                             "停机状态尚未确认", 999, true));
    acq::CommandResult beamOffResult = acq::CommandResult::failed(
        acq::ErrorInfo::make(acq::ErrorCategory::Unknown, "ALL_SOURCES", "emergencyStopAll",
                             "射线源关束状态尚未确认", 903, true));
    acq::CommandResult motionStopResult = acq::CommandResult::failed(
        acq::ErrorInfo::make(acq::ErrorCategory::Unknown, "MOTION", "emergencyStopAll",
                             "运动轴停止状态尚未确认", 904, true));
    acq::CommandResult detectorStopResult = acq::CommandResult::failed(
        acq::ErrorInfo::make(acq::ErrorCategory::Unknown, "DETECTORS", "emergencyStopAll",
                             "探测器停止状态尚未确认", 905, true));
    bool acquisitionWorkerFinished = true;
    bool detectorDirectWorkerFinished = true;
    std::string unfinishedTasksDetail;
};

// Safe-exit coordinator shared by src/main.cpp and automated regression tests:
// 1. Immediately activates shutdownGate and launches parallel hardware safe stop
//    (X-ray OFF, detector stop, motion stop) BEFORE unsaved-document precheck AND
//    BEFORE save-queue dialogs/draining.
// 2. Separates UI exit intent from in-flight hardware stop lifecycle: canceling exit
//    NEVER auto-resumes stopped hardware, keeps shutdownGate active until hardware stop
//    confirms, NEVER blocks the UI thread on thread::join() during immediate retry, and
//    still delivers hardware stop failure alerts & FaultLocked state.
// 3. Commits irreversible save-queue discard (discardOnExit) and transient memory doc
//    cleanup strictly ONCE and ONLY AFTER hardware stop feedback confirms safe stop.
class AppShutdownCoordinator final {
public:
    using RequestDocumentPrecheckFn = std::function<void(std::function<void(bool proceed)>)>;
    using DrainSaveQueueFn = std::function<bool(bool &discard)>;
    using ShowSafetyAlertFn = std::function<void(const ExitHardwareStopReport &report)>;
    using FinishExitFn = std::function<void()>;
    using OnCanceledFn = std::function<void()>;

    struct ShellCloseCallbacks {
        std::function<bool(bool wasRunning)> confirmExit;
        DrainSaveQueueFn drainSaveQueue;
        ShowSafetyAlertFn showSafetyAlert;
        FinishExitFn finishExit;
        OnCanceledFn onCanceled;
        std::function<void()> onStoppingMessage;
        bool drainImageRuntime = true;
    };

    explicit AppShutdownCoordinator(acq::AcquisitionRuntime &runtime,
                                    DeviceModule *devices = nullptr,
                                    ImageModule *images = nullptr,
                                    acq::ImageSaveService *saveService = nullptr);
    ~AppShutdownCoordinator();

    AppShutdownCoordinator(const AppShutdownCoordinator &) = delete;
    AppShutdownCoordinator &operator=(const AppShutdownCoordinator &) = delete;

    // Unified real window-close handler invoked by src/main.cpp shell.setCloseHandler(...)
    // and automated close-entry tests.
    bool handleShellClose(workbench::WorkbenchShell &shell, ShellCloseCallbacks callbacks);

    void beginExit(QWidget *window,
                   bool wasRunning,
                   RequestDocumentPrecheckFn requestDocumentPrecheck,
                   DrainSaveQueueFn drainSaveQueue,
                   ShowSafetyAlertFn showSafetyAlert,
                   FinishExitFn finishExit,
                   OnCanceledFn onCanceled = {},
                   bool drainImageRuntime = true);

    // Convenience overload without document precheck step.
    void beginExit(QWidget *window,
                   bool wasRunning,
                   DrainSaveQueueFn drainSaveQueue,
                   ShowSafetyAlertFn showSafetyAlert,
                   FinishExitFn finishExit,
                   OnCanceledFn onCanceled = {},
                   bool drainImageRuntime = true);

    bool isShutdownVerified() const noexcept { return shutdownVerified_.load(std::memory_order_acquire); }
    bool isShutdownInFlight() const noexcept { return exitIntent_.load(std::memory_order_acquire) != ExitIntent::None; }
    bool isHardwareStopInFlight() const noexcept { return hwStopPhase_.load(std::memory_order_acquire) != HwStopPhase::Idle; }
    bool hasHardwareStopStarted() const noexcept { return hwStopStarted_.load(std::memory_order_acquire); }
    int discardCommitCount() const noexcept { return discardCommitCount_.load(std::memory_order_acquire); }
    void setWorkerWaitTimeoutsForTest(std::chrono::milliseconds acqTimeout,
                                      std::chrono::milliseconds detDirectTimeout) noexcept {
        acquisitionWaitTimeout_ = acqTimeout;
        detectorDirectWaitTimeout_ = detDirectTimeout;
    }
    void waitForBackgroundWorkers();

private:
    enum class ExitIntent : int {
        None = 0,
        Prompting = 1,
        AwaitingStopConfirmation = 2,
        Finalizing = 3,
    };

    enum class HwStopPhase : int {
        Idle = 0,
        Running = 1,
        FailedWindingDown = 2,
    };

    struct WorkerSlot {
        std::thread thread;
        std::shared_ptr<std::atomic<bool>> finished = std::make_shared<std::atomic<bool>>(false);
    };

    struct PrecheckSnapshot {
        struct DocEntry {
            QString documentId;
            std::uint64_t instanceId = 0;
            std::uint64_t contentVersion = 0;
            std::uint64_t workingBufferId = 0;
            bool dirty = false;
            bool liveStream = false;
            bool operator==(const DocEntry &) const = default;
        };
        struct SaveEntry {
            std::uint64_t submittedSeq = 0;
            std::uint64_t failures = 0;
        };
        std::vector<DocEntry> documents;
        bool documentsCaptured = false;
        SaveEntry save;
        bool saveCaptured = false;
    };

    void reapFinishedWorkersNonBlocking();
    bool hasLiveBackgroundWorkers() const;
    std::vector<PrecheckSnapshot::DocEntry> captureDocumentSnapshot() const;
    PrecheckSnapshot::SaveEntry captureSaveQueueSnapshot() const;
    bool hasPrecheckDriftSinceConfirmation() const;
    void runPromptSequenceOnUiThread(std::uint64_t attemptGen);
    void startHardwareStopIfNeeded(bool wasRunning);
    void handleExitCanceledOnUiThread();
    void onEarlyHardwareFailureOnUiThread(std::uint64_t stopGen, ExitHardwareStopReport report);
    void onHardwareStopCompletedOnUiThread(std::uint64_t stopGen, ExitHardwareStopReport report);
    void finalizeStopReportOnUiThread(const ExitHardwareStopReport &report);
    void commitVerifiedExitOnUiThread();

    acq::AcquisitionRuntime &runtime_;
    DeviceModule *devices_ = nullptr;
    ImageModule *images_ = nullptr;
    acq::ImageSaveService *saveService_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);

    std::atomic<bool> shutdownVerified_{false};
    std::atomic<ExitIntent> exitIntent_{ExitIntent::None};
    std::atomic<HwStopPhase> hwStopPhase_{HwStopPhase::Idle};
    std::atomic<bool> hwStopStarted_{false};
    std::atomic<bool> discardCommitted_{false};
    std::atomic<int> discardCommitCount_{0};
    std::chrono::milliseconds acquisitionWaitTimeout_{5000};
    std::chrono::milliseconds detectorDirectWaitTimeout_{3000};

    // UI-thread state for current exit attempt & pending stop report
    std::uint64_t exitAttemptGen_ = 0;
    std::uint64_t hwStopGen_ = 0;
    std::uint64_t alertedStopGen_ = 0;
    bool discardRequested_ = false;
    bool drainImageRuntime_ = true;
    bool deferredVerifiedExitPending_ = false;
    QPointer<QWidget> winGuard_;
    RequestDocumentPrecheckFn requestDocumentPrecheck_;
    DrainSaveQueueFn drainSaveQueue_;
    ShowSafetyAlertFn showSafetyAlert_;
    FinishExitFn finishExit_;
    OnCanceledFn onCanceled_;
    PrecheckSnapshot confirmedPrecheckSnapshot_;
    std::optional<ExitHardwareStopReport> pendingReport_;
    std::optional<ExitHardwareStopReport> deferredVerifiedReport_;

    std::vector<WorkerSlot> workers_;
};

} // namespace ct
