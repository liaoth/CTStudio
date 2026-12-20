#pragma once

#include "acquisition/DomainTypes.h"

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

class QWidget;

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class DeviceModule;
class ImageModule;

struct ExitHardwareStopReport {
    bool ok() const noexcept {
        return emergencyStopResult.ok() && beamOffResult.ok() && motionStopResult.ok();
    }
    acq::CommandResult emergencyStopResult = acq::CommandResult::success();
    acq::CommandResult beamOffResult = acq::CommandResult::success();
    acq::CommandResult motionStopResult = acq::CommandResult::success();
};

// P0-4 & safe-exit coordinator shared by src/main.cpp and automated regression tests:
// 1. Blocks new hazardous tasks and independently launches hardware safe stop
//    (X-ray OFF, detector stop, motion stop) BEFORE save-queue dialogs or disk draining.
// 2. Canceling exit NEVER auto-resumes stopped hardware actions.
// 3. Sets shutdownVerified=true and permits window close ONLY when hardware feedback
//    confirms beam-off, detector-stop, and motion-stop; failures keep monitoring,
//    alarms, and retry capability active.
class AppShutdownCoordinator final {
public:
    using DrainSaveQueueFn = std::function<bool(bool &discard)>;
    using ShowSafetyAlertFn = std::function<void(const ExitHardwareStopReport &report)>;
    using FinishExitFn = std::function<void()>;
    using OnCanceledFn = std::function<void()>;

    explicit AppShutdownCoordinator(acq::AcquisitionRuntime &runtime,
                                    DeviceModule *devices = nullptr,
                                    ImageModule *images = nullptr);
    ~AppShutdownCoordinator();

    AppShutdownCoordinator(const AppShutdownCoordinator &) = delete;
    AppShutdownCoordinator &operator=(const AppShutdownCoordinator &) = delete;

    void beginExit(QWidget *window,
                   bool wasRunning,
                   DrainSaveQueueFn drainSaveQueue,
                   ShowSafetyAlertFn showSafetyAlert,
                   FinishExitFn finishExit,
                   OnCanceledFn onCanceled = {},
                   bool drainImageRuntime = true);

    bool isShutdownVerified() const noexcept { return shutdownVerified_.load(std::memory_order_acquire); }
    bool isShutdownInFlight() const noexcept { return shutdownInFlight_.load(std::memory_order_acquire); }
    bool hasHardwareStopStarted() const noexcept { return hwStopStarted_.load(std::memory_order_acquire); }
    void waitForBackgroundWorkers();

private:
    acq::AcquisitionRuntime &runtime_;
    DeviceModule *devices_ = nullptr;
    ImageModule *images_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> shutdownVerified_{false};
    std::atomic<bool> shutdownInFlight_{false};
    std::atomic<bool> hwStopStarted_{false};
    std::thread hwWorker_;
    std::thread finalizeWorker_;
};

} // namespace ct
