#include <xrayworx/Source.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <deque>
#include <functional>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <vector>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <objbase.h>
#endif

namespace xrayworx {
namespace {

using Clock = std::chrono::steady_clock;

Result failure(ErrorCode code, const char *operation, std::string message, int native = 0) {
    return Result::failure(code, operation, std::move(message), native);
}

void pumpWin32Messages() {
#ifdef _WIN32
    MSG msg{};
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
#endif
}

bool isTransientComError(int nativeCode) noexcept {
#ifdef _WIN32
    const HRESULT hr = static_cast<HRESULT>(nativeCode);
    return hr == RPC_E_CALL_REJECTED ||
           hr == RPC_E_SERVERCALL_RETRYLATER ||
           hr == static_cast<HRESULT>(0x80010115); // RPC_E_RETRY
#else
    (void)nativeCode;
    return false;
#endif
}

} // namespace

struct Source::Impl {
    struct Command {
        std::function<Result()> run;
        std::promise<Result> result;
        bool deferredPromise = false;
        bool urgent = false;
        bool isXRayOn = false;
        std::uint64_t offGeneration = 0;
    };

    std::unique_ptr<Backend> backend;
    mutable std::mutex mutex;
    std::condition_variable changed;
    std::deque<Command> commands;
    std::deque<Event> events;
    Snapshot published;
    Snapshot current; // Accessed exclusively by the STA worker thread.
    bool shuttingDown = false;
    std::uint64_t offGeneration = 0;
    std::atomic<int> urgentPending{0};
    std::chrono::milliseconds staleThreshold{3000};
    Clock::time_point lastFreshMono{};
    Clock::time_point lastPollTick{};
    int consecutivePollErrors = 0;
    std::thread worker;

    std::optional<std::promise<Result>> activeMaintenancePromise;
    bool hasMaintenanceDeadline = false;
    Clock::time_point maintenanceDeadline{};
    std::uint32_t lastFlashoverCount = 0;
    bool lastLockingXray = false;

    explicit Impl(std::unique_ptr<Backend> value) : backend(std::move(value)) {
        if (!backend) {
            throw std::invalid_argument("backend is required");
        }
        backend->setTelemetryPublishCallback([this](const Telemetry &t) {
            std::lock_guard lock(mutex);
            published.telemetry = t;
            if (t.fresh) {
                lastFreshMono = t.updatedAtMono;
            }
        });
        worker = std::thread([this]() { loop(); });
    }

    ~Impl() {
        {
            std::lock_guard lock(mutex);
            shuttingDown = true;
            if (backend) {
                backend->requestInterrupt();
            }
        }
        changed.notify_all();
        if (worker.joinable()) {
            worker.join();
        }
    }

    std::future<Result> submit(std::function<Result()> action, bool deferredPromise = false,
                               bool urgent = false, bool isXRayOn = false,
                               bool cancelPendingXRayOn = false,
                               std::shared_ptr<std::uint64_t> outOffGen = nullptr) {
        Command cmd{std::move(action), {}, deferredPromise, urgent, isXRayOn, 0};
        auto fut = cmd.result.get_future();
        std::vector<Command> canceledOnCommands;
        {
            std::lock_guard lock(mutex);
            if (shuttingDown || (!urgent && commands.size() >= 128)) {
                cmd.result.set_value(
                    failure(ErrorCode::Busy, "submit", "command queue unavailable"));
                return fut;
            }
            if (cancelPendingXRayOn) {
                // Atomically invalidate every queued (not-yet-executed) X-ray ON command
                // inside the queue synchronization boundary so urgent OFF leaping ahead
                // can NEVER leave a stale ON waiting to execute after OFF succeeds!
                ++offGeneration;
                for (auto it = commands.begin(); it != commands.end();) {
                    if (it->isXRayOn) {
                        canceledOnCommands.push_back(std::move(*it));
                        it = commands.erase(it);
                    } else {
                        ++it;
                    }
                }
            }
            cmd.offGeneration = offGeneration;
            if (outOffGen) {
                *outOffGen = offGeneration;
            }
            if (urgent) {
                urgentPending.fetch_add(1, std::memory_order_acq_rel);
                if (backend) {
                    backend->requestInterrupt();
                }
                commands.push_front(std::move(cmd));
            } else {
                commands.push_back(std::move(cmd));
            }
        }
        changed.notify_all();
        // Complete canceled ON futures outside mutex so callers unblock immediately.
        for (auto &canceled : canceledOnCommands) {
            canceled.result.set_value(
                failure(ErrorCode::Canceled, "requestXRayOn",
                        "queued X-ray ON canceled by urgent X-ray OFF"));
        }
        return fut;
    }

    void publish(std::optional<Event> event = std::nullopt) {
        std::lock_guard lock(mutex);
        published = current;
        if (event) {
            if (events.size() >= 128) {
                events.pop_front();
            }
            events.push_back(std::move(*event));
        }
        changed.notify_all();
    }

    void setState(State value) {
        if (current.state != value) {
            current.state = value;
            publish(Event{EventKind::StateChanged, value, current.maintenance, {}});
        } else {
            publish();
        }
    }

    void resolveActiveMaintenance(Result res) {
        hasMaintenanceDeadline = false;
        if (activeMaintenancePromise.has_value()) {
            auto p = std::move(*activeMaintenancePromise);
            activeMaintenancePromise.reset();
            p.set_value(std::move(res));
        }
    }

    void enterFault(Result res) {
        current.lastError = res;
        current.maintenance.active = false;
        resolveActiveMaintenance(res);
        setState(State::Faulted);
        publish(Event{EventKind::Error, current.state, current.maintenance, std::move(res)});
    }

    void normalizeTelemetryFreshness() {
        const auto now = Clock::now();
        if (current.telemetry.fresh) {
            // N5: Honor backend's actual fresh timestamp rather than blindly stamping now,
            // so a ComBackend grace carryover can NEVER extend lastFreshMono past staleThreshold.
            if (current.telemetry.updatedAtMono != Clock::time_point{}) {
                lastFreshMono = current.telemetry.updatedAtMono;
            } else {
                lastFreshMono = now;
                current.telemetry.updatedAtMono = lastFreshMono;
            }
        }
        if (staleThreshold.count() > 0 && lastFreshMono != Clock::time_point{} &&
            (now - lastFreshMono) > staleThreshold) {
            current.telemetry.fresh = false;
            current.telemetry.xrayActualOn = std::nullopt;
        }
    }

    void observeTelemetryTransitions() {
        const auto &t = current.telemetry;
        const bool newFlashover =
            t.flashoverCount > lastFlashoverCount || (t.isLockingXray && !lastLockingXray);
        lastFlashoverCount = t.flashoverCount;
        lastLockingXray = t.isLockingXray;

        if (newFlashover) {
            auto err = failure(ErrorCode::FlashoverLocked, "flashover",
                               t.isLockingXray
                                   ? "Flashover detected; X-ray emission locked by PLC"
                                   : "Non-locking conditioning micro-arc observed during operation");
            publish(Event{EventKind::Flashover, current.state, current.maintenance, err});
            if (current.state == State::Emitting) {
                current.lastError = err;
                enterFault(err);
                return;
            }
            if (current.state == State::Maintenance && t.isLockingXray) {
                current.lastError = err;
                (void)backend->cancelMaintenance(current.maintenance, current.telemetry);
                enterFault(err);
                return;
            }
            if (t.isLockingXray && current.state == State::Ready) {
                current.lastError = err;
                enterFault(err);
                return;
            }
        }

        if (current.state == State::Emitting || current.state == State::Maintenance) {
            const bool isMaint = (current.state == State::Maintenance);
            auto abortActive = [&](Result err) {
                if (isMaint) {
                    (void)backend->cancelMaintenance(current.maintenance, current.telemetry);
                }
                enterFault(std::move(err));
            };
            if (!t.fresh) {
                abortActive(failure(ErrorCode::StaleState, "monitor",
                                    isMaint ? "Telemetry became stale during tube maintenance"
                                            : "Telemetry became stale during X-ray emission"));
                return;
            }
            if (!t.interlockOk) {
                abortActive(failure(ErrorCode::Interlock, "monitor",
                                    isMaint ? "Tube interlock opened during tube maintenance"
                                            : "Tube interlock opened during X-ray emission"));
                return;
            }
            if (current.device.configuredVacuum && !t.vacuumOk) {
                abortActive(failure(ErrorCode::SdkError, "monitor",
                                    isMaint ? "Vacuum fault detected during tube maintenance"
                                            : "Vacuum fault detected during X-ray emission"));
                return;
            }
            if (!t.xrayActualOn.has_value()) {
                abortActive(failure(ErrorCode::SdkError, "monitor",
                                    "X-ray actual emission feedback became unreadable"));
                return;
            }
            if (!isMaint && !(*t.xrayActualOn) && !t.xrayCommandedOn) {
                setState(State::Ready);
            }
        }
    }

    void tick() {
        if (current.state == State::Disconnected || current.state == State::Connecting) {
            return;
        }
        lastPollTick = Clock::now();
        const auto prevMaint = current.maintenance;
        const auto prevKv = current.telemetry.actualKv;
        const auto prevUa = current.telemetry.actualCurrentMicroAmp;
        const auto prevReady = current.telemetry.xrayReady;
        const auto prevOn = current.telemetry.xrayActualOn;
        const auto prevInterlock = current.telemetry.interlockOk;
        const auto prevVacuum = current.telemetry.vacuumOk;
        const auto prevFresh = current.telemetry.fresh;

        auto pollRes = backend->poll(current.device, current.telemetry, current.maintenance);
        if (!pollRes) {
            const bool withinStaleWindow =
                staleThreshold.count() <= 0 || lastFreshMono == Clock::time_point{} ||
                (Clock::now() - lastFreshMono) <= staleThreshold;
            if (isTransientComError(pollRes.nativeCode) && withinStaleWindow &&
                ++consecutivePollErrors <= 5) {
                return;
            }
            consecutivePollErrors = 0;
            if (current.state == State::Maintenance) {
                (void)backend->cancelMaintenance(current.maintenance, current.telemetry);
            }
            enterFault(std::move(pollRes));
            return;
        }
        consecutivePollErrors = 0;
        normalizeTelemetryFreshness();

        observeTelemetryTransitions();

        if (current.state == State::Maintenance) {
            if (current.maintenance.commandState != prevMaint.commandState ||
                std::abs(current.maintenance.progressPercent - prevMaint.progressPercent) > 1e-3) {
                publish(Event{EventKind::MaintenanceProgress, current.state,
                              current.maintenance, {}});
            }

            if (!current.maintenance.active) {
                if (current.maintenance.commandState == CommandState::Ok) {
                    current.lastError = Result::success();
                    setState(State::Ready);
                    resolveActiveMaintenance(Result::success());
                } else {
                    const ErrorCode ec =
                        current.maintenance.commandState == CommandState::Warning
                            ? ErrorCode::SdkError
                            : ErrorCode::SdkError;
                    auto err = failure(
                        ec, "runMaintenance",
                        current.maintenance.errorMessage.empty()
                            ? "Auto-function terminated with error/warning state"
                            : current.maintenance.errorMessage,
                        static_cast<int>(current.maintenance.errorCode));
                    enterFault(std::move(err));
                }
                return;
            }

            if (hasMaintenanceDeadline && Clock::now() >= maintenanceDeadline) {
                hasMaintenanceDeadline = false;
                (void)backend->cancelMaintenance(current.maintenance, current.telemetry);
                auto err = failure(
                    ErrorCode::Timeout, "runMaintenance",
                    current.maintenance.commandState == CommandState::Acknowledged
                        ? "Auto-function remained in Acknowledged state past timeout"
                        : "Auto-function timed out waiting for OK completion");
                enterFault(std::move(err));
                return;
            }
        }

        const bool telemetryChanged =
            std::abs(current.telemetry.actualKv - prevKv) > 1e-3 ||
            std::abs(current.telemetry.actualCurrentMicroAmp - prevUa) > 1e-3 ||
            current.telemetry.xrayReady != prevReady ||
            current.telemetry.xrayActualOn != prevOn ||
            current.telemetry.interlockOk != prevInterlock ||
            current.telemetry.vacuumOk != prevVacuum ||
            current.telemetry.fresh != prevFresh;
        if (telemetryChanged) {
            publish(Event{EventKind::TelemetryUpdated, current.state, current.maintenance, {}});
        } else {
            publish();
        }
    }

    void loop() {
#ifdef _WIN32
        const HRESULT coHr = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const bool comOwnsInit = SUCCEEDED(coHr);
#endif
        for (;;) {
            std::optional<Command> cmd;
            {
                std::unique_lock lock(mutex);
                changed.wait_for(lock, std::chrono::milliseconds(5), [this]() {
                    return shuttingDown || !commands.empty();
                });
                if (shuttingDown) {
                    for (auto &pending : commands) {
                        pending.result.set_value(failure(ErrorCode::Canceled, "shutdown",
                                                         "source is shutting down"));
                    }
                    commands.clear();
                    break;
                }
                if (!commands.empty()) {
                    cmd.emplace(std::move(commands.front()));
                    commands.pop_front();
                    if (cmd->isXRayOn && cmd->offGeneration != offGeneration) {
                        // Belt-and-suspenders: never execute an ON whose offGeneration is stale.
                        auto stale = std::move(*cmd);
                        cmd.reset();
                        lock.unlock();
                        stale.result.set_value(
                            failure(ErrorCode::Canceled, "requestXRayOn",
                                    "stale X-ray ON canceled by urgent X-ray OFF"));
                        continue;
                    }
                    if (cmd->urgent) {
                        if (urgentPending.fetch_sub(1, std::memory_order_acq_rel) <= 1 && backend) {
                            backend->clearInterrupt();
                        }
                    } else if (urgentPending.load(std::memory_order_acquire) == 0 && backend) {
                        backend->clearInterrupt();
                    }
                }
            }

            pumpWin32Messages();

            try {
                bool ranCmd = false;
                if (cmd) {
                    ranCmd = true;
                    if (cmd->deferredPromise) {
                        // Start maintenance asynchronously so XRayOff/cancel remain responsive.
                        auto startRes = cmd->run();
                        if (!startRes) {
                            current.lastError = startRes;
                            publish(Event{EventKind::Error, current.state,
                                          current.maintenance, startRes});
                            cmd->result.set_value(std::move(startRes));
                        } else if (!current.maintenance.active) {
                            // Completed synchronously inside startMaintenance.
                            setState(State::Ready);
                            cmd->result.set_value(Result::success());
                        } else {
                            activeMaintenancePromise = std::move(cmd->result);
                            setState(State::Maintenance);
                            publish(Event{EventKind::MaintenanceProgress, current.state,
                                          current.maintenance, {}});
                        }
                    } else {
                        auto res = cmd->run();
                        if (!res) {
                            current.lastError = res;
                            publish(Event{EventKind::Error, current.state,
                                          current.maintenance, res});
                        } else {
                            publish();
                        }
                        cmd->result.set_value(std::move(res));
                    }
                    cmd.reset();
                }
                const auto pollInterval =
                    (current.device.simulated ||
                     (current.state == State::Maintenance && hasMaintenanceDeadline))
                        ? std::chrono::milliseconds(15)
                        : std::chrono::milliseconds(80);
                if (ranCmd || lastPollTick == Clock::time_point{} ||
                    (Clock::now() - lastPollTick) >= pollInterval) {
                    tick();
                }
            } catch (const std::exception &ex) {
                auto err = failure(ErrorCode::InternalError, "worker", ex.what());
                try {
                    enterFault(err);
                } catch (...) {
                    current.lastError = err;
                    current.state = State::Faulted;
                    publish();
                }
                if (cmd) {
                    cmd->result.set_value(err);
                }
            } catch (...) {
                auto err = failure(ErrorCode::InternalError, "worker",
                                   "unknown backend exception");
                try {
                    enterFault(err);
                } catch (...) {
                    current.lastError = err;
                    current.state = State::Faulted;
                    publish();
                }
                if (cmd) {
                    cmd->result.set_value(err);
                }
            }
        }

        resolveActiveMaintenance(
            failure(ErrorCode::Canceled, "shutdown", "source is shutting down"));
        try {
            if (current.state != State::Disconnected) {
                (void)backend->requestXRayOff(current.telemetry);
                (void)backend->disconnect();
            }
        } catch (...) {
        }
        // Clear callback and destroy COM/SDK backend strictly on the owning STA thread before CoUninitialize.
        if (backend) {
            backend->setTelemetryPublishCallback({});
        }
        backend.reset();
#ifdef _WIN32
        if (comOwnsInit) {
            CoUninitialize();
        }
#endif
    }
};

Source::Source(std::unique_ptr<Backend> backend)
    : impl_(std::make_unique<Impl>(std::move(backend))) {}

Source::~Source() = default;

std::future<Result> Source::connect(ConnectionOptions options) {
    return impl_->submit([p = impl_.get(), options = std::move(options)]() mutable -> Result {
        if (p->current.state != State::Disconnected) {
            return failure(ErrorCode::InvalidState, "connect",
                           "disconnect the previous session first");
        }
        if (options.connectTimeout.count() <= 0 || options.commandTimeout.count() <= 0) {
            return failure(ErrorCode::InvalidArgument, "connect",
                           "connect and command timeouts must be positive");
        }
        p->setState(State::Connecting);
        DeviceInfo info{};
        Telemetry tel{};
        auto res = p->backend->connect(options, info, tel);
        if (!res) {
            (void)p->backend->disconnect();
            p->current.device = {};
            p->current.telemetry = {};
            p->current.lastError = res;
            p->setState(State::Disconnected);
            return res;
        }
        p->staleThreshold = options.staleThreshold;
        p->lastFreshMono = tel.fresh ? Clock::now() : Clock::time_point{};
        if (tel.fresh && tel.updatedAtMono == Clock::time_point{}) {
            tel.updatedAtMono = p->lastFreshMono;
        }
        p->current.device = std::move(info);
        p->current.telemetry = std::move(tel);
        p->current.maintenance = {};
        p->current.lastError = Result::success();
        p->lastFlashoverCount = p->current.telemetry.flashoverCount;
        p->lastLockingXray = p->current.telemetry.isLockingXray;
        if (p->current.telemetry.isLockingXray) {
            p->setState(State::Faulted);
        } else {
            p->setState(State::Ready);
        }
        return Result::success();
    });
}

std::future<Result> Source::disconnect() {
    return impl_->submit(
        [p = impl_.get()]() -> Result {
            if (p->current.state == State::Disconnected) {
                return Result::success();
            }
            Result offRes = Result::success();
            if (p->current.state == State::Maintenance) {
                auto cancelRes = p->backend->cancelMaintenance(p->current.maintenance, p->current.telemetry);
                p->resolveActiveMaintenance(
                    failure(ErrorCode::Canceled, "disconnect", "canceled by disconnect"));
                // N4: Even if cancelMaintenance() fails, ALWAYS send an independent XRayOff!
                if (!cancelRes || !p->current.telemetry.confirmedXRayOff()) {
                    auto forcedOff = p->backend->requestXRayOff(p->current.telemetry);
                    offRes = !forcedOff ? forcedOff : cancelRes;
                } else {
                    offRes = cancelRes;
                }
            } else {
                offRes = p->backend->requestXRayOff(p->current.telemetry);
            }
            auto discRes = p->backend->disconnect();
            p->current.device = {};
            p->current.telemetry = {};
            p->current.maintenance = {};
            p->lastFlashoverCount = 0;
            p->lastLockingXray = false;
            p->lastFreshMono = Clock::time_point{};
            p->lastPollTick = Clock::time_point{};
            p->consecutivePollErrors = 0;
            if (!offRes) {
                p->current.lastError = offRes;
                p->setState(State::Disconnected);
                return offRes;
            }
            p->setState(discRes ? State::Disconnected : State::Faulted);
            return discRes;
        },
        false, true, false, true);
}

std::future<Result> Source::query() {
    return impl_->submit([p = impl_.get()]() -> Result {
        if (p->current.state == State::Disconnected || p->current.state == State::Connecting) {
            return failure(ErrorCode::Disconnected, "query", "source is not connected");
        }
        auto res = p->backend->poll(p->current.device, p->current.telemetry,
                                    p->current.maintenance);
        if (!res) {
            p->enterFault(res);
            return res;
        }
        p->consecutivePollErrors = 0;
        p->normalizeTelemetryFreshness();
        p->observeTelemetryTransitions();
        return Result::success();
    });
}

std::future<Result> Source::setParameters(DemandParameters params) {
    return impl_->submit([p = impl_.get(), params]() -> Result {
        if (p->current.state != State::Ready && p->current.state != State::Emitting) {
            return failure(ErrorCode::InvalidState, "setParameters",
                           "source must be Ready or Emitting to update parameters");
        }
        if (!std::isfinite(params.kv) || !std::isfinite(params.currentMicroAmp) ||
            params.kv <= 0.0 || params.currentMicroAmp <= 0.0) {
            return failure(ErrorCode::InvalidArgument, "setParameters",
                           "kV and current must be finite positive values");
        }
        if (params.targetPowerWatts.has_value() &&
            (!std::isfinite(*params.targetPowerWatts) || *params.targetPowerWatts <= 0.0)) {
            return failure(ErrorCode::InvalidArgument, "setParameters",
                           "target power must be finite positive");
        }
        return p->backend->setParameters(params, p->current.telemetry);
    });
}

std::future<Result> Source::runMaintenance(MaintenanceOptions options) {
    return impl_->submit(
        [p = impl_.get(), options]() -> Result {
            if (p->current.state != State::Ready) {
                return failure(ErrorCode::InvalidState, "runMaintenance",
                               "source must be Ready to start maintenance");
            }
            if (!options.noTimeout && options.timeout.count() <= 0) {
                return failure(ErrorCode::InvalidArgument, "runMaintenance",
                               "maintenance timeout must be positive");
            }
            p->hasMaintenanceDeadline = !options.noTimeout;
            if (p->hasMaintenanceDeadline) {
                p->maintenanceDeadline = Clock::now() + options.timeout;
            }
            p->current.maintenance = {};
            p->current.maintenance.kind = options.kind;
            return p->backend->startMaintenance(options, p->current.maintenance,
                                                p->current.telemetry);
        },
        true);
}

std::future<Result> Source::cancelMaintenance() {
    return impl_->submit(
        [p = impl_.get()]() -> Result {
            if (p->current.state != State::Maintenance) {
                return Result::success();
            }
            auto res = p->backend->cancelMaintenance(p->current.maintenance, p->current.telemetry);
            p->hasMaintenanceDeadline = false;
            p->current.maintenance.active = false;
            p->resolveActiveMaintenance(
                failure(ErrorCode::Canceled, "cancelMaintenance", "maintenance canceled"));
            p->setState(res ? State::Ready : State::Faulted);
            return res;
        },
        false, true, false, true);
}

std::future<Result> Source::requestXRayOn() {
    auto enqueuedOffGen = std::make_shared<std::uint64_t>(0);
    return impl_->submit(
        [p = impl_.get(), enqueuedOffGen]() -> Result {
            {
                std::lock_guard lock(p->mutex);
                if (p->offGeneration != *enqueuedOffGen) {
                    return failure(ErrorCode::Canceled, "requestXRayOn",
                                   "X-ray ON superseded by urgent X-ray OFF");
                }
            }
            if (p->current.state != State::Ready && p->current.state != State::Emitting) {
                return failure(ErrorCode::InvalidState, "requestXRayOn",
                               "source must be Ready to turn X-ray ON");
            }
            auto res = p->backend->requestXRayOn(p->current.telemetry);
            if (!res) {
                return res;
            }
            p->current.lastError = Result::success();
            p->setState(State::Emitting);
            return Result::success();
        },
        false, false, true, false, enqueuedOffGen);
}

std::future<Result> Source::requestXRayOff() {
    return impl_->submit(
        [p = impl_.get()]() -> Result {
            if (p->current.state == State::Disconnected) {
                return Result::success();
            }
            Result res = Result::success();
            if (p->current.state == State::Maintenance) {
                auto cancelRes = p->backend->cancelMaintenance(p->current.maintenance, p->current.telemetry);
                p->resolveActiveMaintenance(
                    failure(ErrorCode::Canceled, "requestXRayOff",
                            "maintenance aborted by X-ray OFF"));
                // N4: Never skip independent XRayOff when cancelMaintenance() fails!
                if (!cancelRes || !p->current.telemetry.confirmedXRayOff()) {
                    auto forcedOff = p->backend->requestXRayOff(p->current.telemetry);
                    res = !forcedOff ? forcedOff : cancelRes;
                } else {
                    res = cancelRes;
                }
            } else {
                res = p->backend->requestXRayOff(p->current.telemetry);
            }
            if (!res) {
                p->enterFault(res);
                return res;
            }
            if (p->current.state != State::Faulted) {
                p->setState(State::Ready);
            }
            return Result::success();
        },
        false, true, false, true);
}

std::future<Result> Source::resetFault() {
    return impl_->submit([p = impl_.get()]() -> Result {
        if (p->current.state == State::Disconnected || p->current.state == State::Connecting) {
            return failure(ErrorCode::Disconnected, "resetFault", "source is not connected");
        }
        auto res = p->backend->resetFault(p->current.telemetry);
        if (!res) {
            return res;
        }
        p->current.lastError = Result::success();
        p->lastLockingXray = p->current.telemetry.isLockingXray;
        if (p->current.state == State::Faulted) {
            p->setState(State::Ready);
        }
        return Result::success();
    });
}

Snapshot Source::snapshot() const {
    std::lock_guard lock(impl_->mutex);
    return impl_->published;
}

std::optional<Event> Source::waitEvent(std::chrono::milliseconds timeout) {
    std::unique_lock lock(impl_->mutex);
    if (!impl_->changed.wait_for(lock, timeout, [this]() {
            return !impl_->events.empty() || impl_->shuttingDown;
        })) {
        return std::nullopt;
    }
    if (impl_->events.empty()) {
        return std::nullopt;
    }
    Event ev = std::move(impl_->events.front());
    impl_->events.pop_front();
    return ev;
}

std::optional<Event> Source::tryPopEvent() {
    std::lock_guard lock(impl_->mutex);
    if (impl_->events.empty()) {
        return std::nullopt;
    }
    Event ev = std::move(impl_->events.front());
    impl_->events.pop_front();
    return ev;
}

} // namespace xrayworx
