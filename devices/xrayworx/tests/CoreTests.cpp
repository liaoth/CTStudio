#include <xrayworx/Source.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

namespace {

int gFailures = 0;

void expect(bool cond, const char *expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define EXPECT(x) expect((x), #x, __LINE__)

void testConnectLifecycleAndErrors() {
    xrayworx::SimulatedOptions failOpts;
    failOpts.failConnect = true;
    xrayworx::Source failSrc(xrayworx::makeSimulatedBackend(failOpts));
    auto res = failSrc.connect().get();
    EXPECT(!res);
    EXPECT(res.code == xrayworx::ErrorCode::Disconnected);
    EXPECT(failSrc.snapshot().state == xrayworx::State::Disconnected);

    xrayworx::SimulatedOptions opts;
    opts.commandSettleMs = 5;
    std::shared_ptr<xrayworx::SimulatedControl> ctrl;
    xrayworx::Source src(xrayworx::makeSimulatedBackend(opts, &ctrl));

    // Operations before connect fail explicitly
    EXPECT(!src.setParameters({100.0, 100.0}).get());
    EXPECT(!src.requestXRayOn().get());

    // Invalid timeout rejected
    xrayworx::ConnectionOptions badConn;
    badConn.connectTimeout = std::chrono::milliseconds(0);
    EXPECT(src.connect(badConn).get().code == xrayworx::ErrorCode::InvalidArgument);

    // Connect succeeds
    EXPECT(static_cast<bool>(src.connect().get()));
    auto snap = src.snapshot();
    EXPECT(snap.state == xrayworx::State::Ready);
    EXPECT(snap.device.simulated);
    EXPECT(snap.device.serialNumber == "SIM-XRW300-001");
    EXPECT(snap.telemetry.confirmedXRayOff());
    EXPECT(!snap.telemetry.startupCompleted);

    // Duplicate connect rejected
    EXPECT(src.connect().get().code == xrayworx::ErrorCode::InvalidState);

    // Disconnect succeeds and is idempotent
    EXPECT(static_cast<bool>(src.disconnect().get()));
    EXPECT(src.snapshot().state == xrayworx::State::Disconnected);
    EXPECT(static_cast<bool>(src.disconnect().get()));
}

void testStartUpParametersAndEmission() {
    xrayworx::SimulatedOptions opts;
    opts.commandSettleMs = 10;
    std::shared_ptr<xrayworx::SimulatedControl> ctrl;
    xrayworx::Source src(xrayworx::makeSimulatedBackend(opts, &ctrl));
    EXPECT(static_cast<bool>(src.connect().get()));

    // Must run StartUp before X-Ray ON
    auto onBeforeStartUp = src.requestXRayOn().get();
    EXPECT(!onBeforeStartUp);
    EXPECT(onBeforeStartUp.code == xrayworx::ErrorCode::InvalidState);

    // Envelope checks: kV, current, power
    EXPECT(src.setParameters({350.0, 100.0}).get().code == xrayworx::ErrorCode::InvalidArgument);
    EXPECT(src.setParameters({10.0, 100.0}).get().code == xrayworx::ErrorCode::InvalidArgument);
    EXPECT(src.setParameters({300.0, 1100.0}).get().code == xrayworx::ErrorCode::InvalidArgument);
    // 250 kV * 1500 uA? Try 250 kV * 1300? Within uA=1000: 300 kV * 1001 or 300 kV * 1000 = 300W ok
    EXPECT(static_cast<bool>(src.setParameters({200.0, 800.0}).get())); // 160 W

    // Run StartUp
    xrayworx::MaintenanceOptions su;
    su.kind = xrayworx::AutoFunction::StartUp;
    EXPECT(static_cast<bool>(src.runMaintenance(su).get()));
    auto snap = src.snapshot();
    EXPECT(snap.state == xrayworx::State::Ready);
    EXPECT(snap.telemetry.startupCompleted);

    // SmartRefresh +10 kV check
    EXPECT(static_cast<bool>(src.setParameters({295.0, 500.0}).get()));
    xrayworx::MaintenanceOptions sr;
    sr.kind = xrayworx::AutoFunction::SmartRefresh;
    EXPECT(src.runMaintenance(sr).get().code == xrayworx::ErrorCode::InvalidArgument);

    EXPECT(static_cast<bool>(src.setParameters({200.0, 500.0}).get()));
    EXPECT(static_cast<bool>(src.runMaintenance(sr).get()));

    // FilamentAdjust & CenterActive
    xrayworx::MaintenanceOptions fa;
    fa.kind = xrayworx::AutoFunction::FilamentAdjust;
    EXPECT(static_cast<bool>(src.runMaintenance(fa).get()));
    xrayworx::MaintenanceOptions ca;
    ca.kind = xrayworx::AutoFunction::CenterActive;
    EXPECT(static_cast<bool>(src.runMaintenance(ca).get()));

    // X-Ray ON and OFF
    EXPECT(static_cast<bool>(src.requestXRayOn().get()));
    snap = src.snapshot();
    EXPECT(snap.state == xrayworx::State::Emitting);
    EXPECT(snap.telemetry.xrayActualOn.value_or(false));
    EXPECT(snap.telemetry.xrayReady);
    EXPECT(snap.telemetry.actualKv == 200.0);
    EXPECT(snap.telemetry.actualCurrentMicroAmp == 500.0);

    EXPECT(static_cast<bool>(src.requestXRayOff().get()));
    snap = src.snapshot();
    EXPECT(snap.state == xrayworx::State::Ready);
    EXPECT(snap.telemetry.confirmedXRayOff());
    EXPECT(!snap.telemetry.xrayReady);
}

void testFaultsAccessAndCancel() {
    xrayworx::SimulatedOptions opts;
    opts.commandSettleMs = 80;
    std::shared_ptr<xrayworx::SimulatedControl> ctrl;
    xrayworx::Source src(xrayworx::makeSimulatedBackend(opts, &ctrl));
    EXPECT(static_cast<bool>(src.connect().get()));

    // Async maintenance can be canceled immediately by requestXRayOff
    xrayworx::MaintenanceOptions su;
    su.kind = xrayworx::AutoFunction::StartUp;
    auto maintFut = src.runMaintenance(su);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT(static_cast<bool>(src.requestXRayOff().get()));
    auto maintRes = maintFut.get();
    EXPECT(!maintRes);
    EXPECT(maintRes.code == xrayworx::ErrorCode::Canceled);

    // Now complete StartUp normally
    EXPECT(static_cast<bool>(src.runMaintenance(su).get()));

    // Acknowledged-only command times out (never treated as complete)
    ctrl->injectCommandAcknowledgeOnly(true);
    xrayworx::MaintenanceOptions ca;
    ca.kind = xrayworx::AutoFunction::CenterActive;
    ca.timeout = std::chrono::milliseconds(40);
    auto ackRes = src.runMaintenance(ca).get();
    EXPECT(!ackRes);
    EXPECT(ackRes.code == xrayworx::ErrorCode::Timeout);
    EXPECT(static_cast<bool>(src.resetFault().get()));
    EXPECT(src.requestXRayOn().get().code == xrayworx::ErrorCode::Timeout);
    ctrl->injectCommandAcknowledgeOnly(false);

    // Read/write access gating
    ctrl->injectAccessRights(true, false);
    EXPECT(src.setParameters({120.0, 100.0}).get().code == xrayworx::ErrorCode::PermissionDenied);
    EXPECT(src.requestXRayOn().get().code == xrayworx::ErrorCode::PermissionDenied);
    ctrl->injectAccessRights(true, true);

    // Flashover during emission locks X-ray and faults until cleared + reset
    EXPECT(static_cast<bool>(src.requestXRayOn().get()));
    ctrl->injectFlashover(true);
    (void)src.query().get();
    auto snap = src.snapshot();
    EXPECT(snap.state == xrayworx::State::Faulted);
    EXPECT(snap.telemetry.flashoverCount == 1);
    EXPECT(snap.telemetry.isLockingXray);
    EXPECT(!snap.telemetry.xrayReady);
    EXPECT(!src.resetFault().get());
    ctrl->clearFlashoverLock();
    EXPECT(static_cast<bool>(src.resetFault().get()));
    EXPECT(src.snapshot().state == xrayworx::State::Ready);

    // Unconfirmed X-Ray OFF leaves actual state unknown (std::nullopt) and blocks reset
    EXPECT(static_cast<bool>(src.requestXRayOn().get()));
    ctrl->injectUnconfirmedXRayOff(true);
    auto offRes = src.requestXRayOff().get();
    EXPECT(!offRes);
    snap = src.snapshot();
    EXPECT(!snap.telemetry.xrayActualOn.has_value());
    EXPECT(!snap.telemetry.confirmedXRayOff());
    EXPECT(!src.resetFault().get());
    ctrl->injectUnconfirmedXRayOff(false);
    EXPECT(static_cast<bool>(src.resetFault().get()));

    // P1-06: Urgent requestXRayOff preempts a long ack-only requestXRayOn without starving
    ctrl->injectCommandAcknowledgeOnly(true);
    auto slowOnFut = src.requestXRayOn();
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    const auto tOff0 = std::chrono::steady_clock::now();
    auto urgentOff = src.requestXRayOff().get();
    const auto offElapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  std::chrono::steady_clock::now() - tOff0).count();
    EXPECT(static_cast<bool>(urgentOff));
    EXPECT(offElapsedMs < 250);
    auto slowOnRes = slowOnFut.get();
    EXPECT(!slowOnRes);
    ctrl->injectCommandAcknowledgeOnly(false);

    // P1-07: Repeated maintenance after StartUp still runs full lifecycle and cancels cleanly
    xrayworx::MaintenanceOptions fa2;
    fa2.kind = xrayworx::AutoFunction::FilamentAdjust;
    auto faFut = src.runMaintenance(fa2);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    EXPECT(static_cast<bool>(src.requestXRayOff().get()));
    auto faRes = faFut.get();
    EXPECT(!faRes);
    EXPECT(faRes.code == xrayworx::ErrorCode::Canceled);
    EXPECT(src.snapshot().telemetry.confirmedXRayOff());

    // Non-locking flashover during maintenance is advisory and must NOT abort conditioning,
    // whereas locking flashover during maintenance MUST fault.
    xrayworx::MaintenanceOptions rfNonLock;
    rfNonLock.kind = xrayworx::AutoFunction::Refresh;
    auto rfFut = src.runMaintenance(rfNonLock);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ctrl->injectFlashover(false);
    auto rfRes = rfFut.get();
    EXPECT(static_cast<bool>(rfRes));
    EXPECT(src.snapshot().state == xrayworx::State::Ready);

    xrayworx::MaintenanceOptions rfLock;
    rfLock.kind = xrayworx::AutoFunction::Refresh;
    auto rfLockFut = src.runMaintenance(rfLock);
    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    ctrl->injectFlashover(true);
    auto rfLockRes = rfLockFut.get();
    EXPECT(!rfLockRes);
    EXPECT(rfLockRes.code == xrayworx::ErrorCode::FlashoverLocked);
    EXPECT(src.snapshot().state == xrayworx::State::Faulted);
    ctrl->clearFlashoverLock();
    EXPECT(static_cast<bool>(src.resetFault().get()));
}

void testCancelMaintenanceFallbackAndStaleCarryover() {
    struct CustomBackend final : public xrayworx::Backend {
        std::atomic<int> cancelMaintCalls{0};
        std::atomic<int> xrayOffCalls{0};
        std::atomic<bool> inMaint{false};
        std::atomic<bool> xrayOn{false};
        std::atomic<bool> freezeTimestamp{false};
        std::chrono::steady_clock::time_point frozenAt = std::chrono::steady_clock::now();
        std::mutex gateMutex;
        std::condition_variable gateCv;
        std::atomic<bool> missingOffFeedback{false};
        bool holdOff = true;
        bool waitingForOff = false;
        bool holdPollEntry = false;
        bool holdPollExit = false;
        bool waitingAtEntry = false;
        bool waitingAtExit = false;
        int passThroughPolls = 0;

        xrayworx::Result connect(const xrayworx::ConnectionOptions &,
                                 xrayworx::DeviceInfo &info,
                                 xrayworx::Telemetry &t) override {
            info.simulated = false;
            info.serialNumber = "AUDIT-S300-01";
            info.baseVersion = "1.0";
            info.supportsRefresh = true;
            t.fresh = true;
            t.updatedAtMono = std::chrono::steady_clock::now();
            t.tubeState = xrayworx::TubeState::Operational;
            t.xrayActualOn = false;
            t.xrayReady = true;
            t.interlockOk = true;
            t.hasReadAccess = true;
            t.hasReadWriteAccess = true;
            t.hvAccess = xrayworx::AccessState::ReadWrite;
            t.currentAccess = xrayworx::AccessState::ReadWrite;
            t.xrayOnAccess = xrayworx::AccessState::ReadWrite;
            t.xrayOffAccess = xrayworx::AccessState::ReadWrite;
            t.startupCompleted = true;
            return xrayworx::Result::success();
        }
        xrayworx::Result disconnect() override { return xrayworx::Result::success(); }
        xrayworx::Result poll(xrayworx::DeviceInfo &,
                              xrayworx::Telemetry &t,
                              xrayworx::MaintenanceProgress &m) override {
            bool bypassExitHold = false;
            {
                std::unique_lock<std::mutex> lk(gateMutex);
                if (passThroughPolls > 0) {
                    --passThroughPolls;
                    bypassExitHold = true;
                } else if (holdPollEntry) {
                    waitingAtEntry = true;
                    gateCv.notify_all();
                    gateCv.wait_for(lk, std::chrono::seconds(5), [&]() {
                        return !holdPollEntry || passThroughPolls > 0;
                    });
                    waitingAtEntry = false;
                    if (passThroughPolls > 0) {
                        --passThroughPolls;
                        bypassExitHold = true;
                    }
                }
            }
            t.fresh = true;
            t.updatedAtMono = freezeTimestamp.load() ? frozenAt : std::chrono::steady_clock::now();
            t.tubeState = inMaint.load() ? xrayworx::TubeState::ProcessingAutoFunc : xrayworx::TubeState::Operational;
            t.xrayActualOn = xrayOn.load();
            t.xrayReady = true;
            t.interlockOk = true;
            m.active = inMaint.load();
            if (!bypassExitHold) {
                std::unique_lock<std::mutex> lk(gateMutex);
                if (holdPollExit) {
                    waitingAtExit = true;
                    gateCv.notify_all();
                    gateCv.wait_for(lk, std::chrono::seconds(5), [&]() {
                        return !holdPollExit;
                    });
                    waitingAtExit = false;
                }
            }
            return xrayworx::Result::success();
        }
        xrayworx::Result setParameters(const xrayworx::DemandParameters &, xrayworx::Telemetry &) override {
            return xrayworx::Result::success();
        }
        xrayworx::Result startMaintenance(const xrayworx::MaintenanceOptions &opts,
                                          xrayworx::MaintenanceProgress &m,
                                          xrayworx::Telemetry &t) override {
            inMaint.store(true);
            xrayOn.store(true);
            m.active = true;
            m.kind = opts.kind;
            t.tubeState = xrayworx::TubeState::ProcessingAutoFunc;
            t.xrayActualOn = true;
            t.updatedAtMono = std::chrono::steady_clock::now();
            return xrayworx::Result::success();
        }
        xrayworx::Result cancelMaintenance(xrayworx::MaintenanceProgress &,
                                           xrayworx::Telemetry &) override {
            cancelMaintCalls.fetch_add(1);
            // Simulate COM failure on cancelMaintenance to verify N4 fallback to requestXRayOff
            return xrayworx::Result::failure(xrayworx::ErrorCode::SdkError, "cancelMaintenance",
                                             "simulated cancelMaintenance COM failure");
        }
        xrayworx::Result requestXRayOn(xrayworx::Telemetry &t) override {
            xrayOn.store(true);
            t.xrayActualOn = true;
            t.updatedAtMono = std::chrono::steady_clock::now();
            return xrayworx::Result::success();
        }
        xrayworx::Result requestXRayOff(xrayworx::Telemetry &t) override {
            xrayOffCalls.fetch_add(1);
            if (missingOffFeedback.load()) {
                t.xrayActualOn.reset();
                return xrayworx::Result::success();
            }
            {
                std::unique_lock lock(gateMutex);
                waitingForOff = true;
                gateCv.notify_all();
                gateCv.wait_for(lock, std::chrono::seconds(2), [&]{return !holdOff;});
            }
            inMaint.store(false);
            xrayOn.store(false);
            t.tubeState = xrayworx::TubeState::Operational;
            t.xrayActualOn = false;
            t.fresh = true;
            t.updatedAtMono = std::chrono::steady_clock::now();
            return xrayworx::Result::success();
        }
        xrayworx::Result resetFault(xrayworx::Telemetry &t) override {
            t.fresh = true;
            t.updatedAtMono = std::chrono::steady_clock::now();
            return xrayworx::Result::success();
        }
    };

    auto rawBackend = std::make_unique<CustomBackend>();
    auto *backend = rawBackend.get();
    xrayworx::Source src(std::move(rawBackend));
    xrayworx::ConnectionOptions conn;
    conn.staleThreshold = std::chrono::milliseconds(80);
    EXPECT(static_cast<bool>(src.connect(conn).get()));

    // N4: Even when cancelMaintenance() fails, requestXRayOff() MUST still invoke backend->requestXRayOff(),
    // confirm X-ray OFF, and surface the cancelMaintenance error fail-closed.
    xrayworx::MaintenanceOptions maint;
    maint.kind = xrayworx::AutoFunction::Refresh;
    auto maintFut = src.runMaintenance(maint);
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
    auto off = src.requestXRayOff();
    {
        std::unique_lock lock(backend->gateMutex);
        EXPECT(backend->gateCv.wait_for(lock, std::chrono::seconds(1), [&]{return backend->waitingForOff;}));
        EXPECT(maintFut.wait_for(std::chrono::milliseconds(0)) == std::future_status::timeout);
        backend->holdOff = false;
        backend->gateCv.notify_all();
    }
    const auto offRes = off.get();
    EXPECT(!offRes);
    EXPECT(src.snapshot().state == xrayworx::State::Faulted);
    EXPECT(backend->cancelMaintCalls.load() >= 1);
    EXPECT(backend->xrayOffCalls.load() >= 1);
    EXPECT(src.snapshot().telemetry.confirmedXRayOff());
    const auto maintRes = maintFut.get();
    EXPECT(!maintRes);
    EXPECT(static_cast<bool>(src.resetFault().get()));

    backend->missingOffFeedback.store(true);
    EXPECT(src.requestXRayOff().get().code == xrayworx::ErrorCode::StaleState);
    EXPECT(src.snapshot().state == xrayworx::State::Faulted);
    backend->missingOffFeedback.store(false);
    EXPECT(static_cast<bool>(src.resetFault().get()));

    // N5: Carried-over fresh=true with an old updatedAtMono MUST expire inside query() ITSELF
    // before publish() / future settlement, WITHOUT relying on the subsequent periodic tick().
    // Deterministically hold the post-query tick() at poll() entry via barrier to prove this!
    struct GateGuard {
        CustomBackend *b;
        ~GateGuard() {
            if (!b) return;
            {
                std::lock_guard<std::mutex> lk(b->gateMutex);
                b->holdPollEntry = false;
                b->holdPollExit = false;
                b->passThroughPolls = 0;
            }
            b->gateCv.notify_all();
        }
    } gateGuard{backend};

    // 1) Pause a healthy periodic tick() at poll() exit (it already stamped a fresh timestamp).
    {
        std::unique_lock<std::mutex> lk(backend->gateMutex);
        backend->holdPollExit = true;
        EXPECT(backend->gateCv.wait_for(lk, std::chrono::seconds(5),
                                        [&]() { return backend->waitingAtExit; }));
    }
    // 2) While paused, freeze timestamp to 200 ms ago (> 80 ms staleThreshold), queue query(),
    //    allow ONLY query()'s poll() to pass through, and hold the subsequent tick() at poll() entry!
    backend->frozenAt = std::chrono::steady_clock::now() - std::chrono::milliseconds(200);
    backend->freezeTimestamp.store(true);
    auto staleQueryFut = src.query();
    {
        std::lock_guard<std::mutex> lk(backend->gateMutex);
        backend->passThroughPolls = 1;
        backend->holdPollEntry = true;
        backend->holdPollExit = false;
    }
    backend->gateCv.notify_all();
    EXPECT(static_cast<bool>(staleQueryFut.get()));
    // Wait until post-query tick() is deterministically blocked at poll() entry (never completed).
    {
        std::unique_lock<std::mutex> lk(backend->gateMutex);
        EXPECT(backend->gateCv.wait_for(lk, std::chrono::seconds(5),
                                        [&]() { return backend->waitingAtEntry; }));
    }
    const auto staleSnap = src.snapshot();
    EXPECT(!staleSnap.telemetry.fresh);
    EXPECT(!staleSnap.telemetry.xrayActualOn.has_value());

    // 3) Now verify recovery with a valid fresh timestamp inside query() itself before next tick()!
    //    First let the currently entry-held tick() finish its stale poll and pause at poll() exit.
    {
        std::unique_lock<std::mutex> lk(backend->gateMutex);
        backend->holdPollExit = true;
        backend->holdPollEntry = false;
        backend->gateCv.notify_all();
        EXPECT(backend->gateCv.wait_for(lk, std::chrono::seconds(5),
                                        [&]() { return backend->waitingAtExit; }));
    }
    backend->freezeTimestamp.store(false);
    auto freshQueryFut = src.query();
    {
        std::lock_guard<std::mutex> lk(backend->gateMutex);
        backend->passThroughPolls = 1;
        backend->holdPollEntry = true;
        backend->holdPollExit = false;
    }
    backend->gateCv.notify_all();
    EXPECT(static_cast<bool>(freshQueryFut.get()));
    {
        std::unique_lock<std::mutex> lk(backend->gateMutex);
        EXPECT(backend->gateCv.wait_for(lk, std::chrono::seconds(5),
                                        [&]() { return backend->waitingAtEntry; }));
    }
    const auto recoveredSnap = src.snapshot();
    EXPECT(recoveredSnap.telemetry.fresh);
    EXPECT(recoveredSnap.telemetry.xrayActualOn.has_value());
    EXPECT(recoveredSnap.telemetry.confirmedXRayOff());

    // Release gate before disconnect()
    {
        std::lock_guard<std::mutex> lk(backend->gateMutex);
        backend->holdPollEntry = false;
        backend->holdPollExit = false;
    }
    backend->gateCv.notify_all();
    EXPECT(static_cast<bool>(src.disconnect().get()));
}

void testUrgentOffCancelsQueuedXRayOnBeforeBackendExecution() {
    xrayworx::SimulatedOptions opts;
    opts.commandSettleMs = 5;
    std::shared_ptr<xrayworx::SimulatedControl> ctrl;
    xrayworx::Source src(xrayworx::makeSimulatedBackend(opts, &ctrl));

    EXPECT(static_cast<bool>(src.connect({}).get()));
    xrayworx::MaintenanceOptions su;
    su.kind = xrayworx::AutoFunction::StartUp;
    EXPECT(static_cast<bool>(src.runMaintenance(su).get()));
    EXPECT(src.snapshot().state == xrayworx::State::Ready);

    const auto backendOnBefore = ctrl->backendXRayOnExecutionCount();

    std::promise<void> paramsEntered;
    auto paramsEnteredFut = paramsEntered.get_future();
    std::promise<void> releaseParams;
    auto releaseParamsFut = releaseParams.get_future().share();
    std::atomic<bool> hookFired{false};

    ctrl->setSetParametersHookForTest([&]() {
        if (!hookFired.exchange(true)) {
            paramsEntered.set_value();
            releaseParamsFut.wait();
        }
    });

    // Occupy the STA worker inside setParameters() so the subsequent requestXRayOn()
    // is deterministically queued in Source::commands without yet executing.
    auto paramsFut = src.setParameters({120.0, 100.0});
    EXPECT(paramsEnteredFut.wait_for(std::chrono::seconds(3)) == std::future_status::ready);

    auto queuedOnFut = src.requestXRayOn();
    EXPECT(ctrl->backendXRayOnExecutionCount() == backendOnBefore);

    // Issue urgent requestXRayOff() while old ON is still queued behind setParameters().
    // Queued ON must be canceled immediately inside the queue synchronization boundary!
    auto urgentOffFut = src.requestXRayOff();
    const auto onWaitBeforeRelease = queuedOnFut.wait_for(std::chrono::seconds(2));
    EXPECT(onWaitBeforeRelease == std::future_status::ready);

    // Unconditionally clear hook and release the barrier BEFORE calling any .get() so a
    // regression in cancellation still reports failure in bounded time without deadlocking.
    ctrl->setSetParametersHookForTest({});
    releaseParams.set_value();

    const auto paramsWait = paramsFut.wait_for(std::chrono::seconds(3));
    EXPECT(paramsWait == std::future_status::ready);
    if (paramsWait == std::future_status::ready) {
        EXPECT(static_cast<bool>(paramsFut.get()));
    }

    const auto offWait = urgentOffFut.wait_for(std::chrono::seconds(3));
    EXPECT(offWait == std::future_status::ready);
    if (offWait == std::future_status::ready) {
        EXPECT(static_cast<bool>(urgentOffFut.get()));
    }

    const auto onWaitFinal = (onWaitBeforeRelease == std::future_status::ready)
                                 ? onWaitBeforeRelease
                                 : queuedOnFut.wait_for(std::chrono::seconds(2));
    EXPECT(onWaitFinal == std::future_status::ready);
    if (onWaitFinal == std::future_status::ready) {
        const auto queuedOnRes = queuedOnFut.get();
        EXPECT(!queuedOnRes);
        EXPECT(queuedOnRes.code == xrayworx::ErrorCode::Canceled);
    }

    auto queryFut = src.query();
    const auto queryWait = queryFut.wait_for(std::chrono::seconds(3));
    EXPECT(queryWait == std::future_status::ready);
    if (queryWait == std::future_status::ready) {
        EXPECT(static_cast<bool>(queryFut.get()));
    }

    EXPECT(ctrl->backendXRayOnExecutionCount() == backendOnBefore);
    EXPECT(src.snapshot().telemetry.confirmedXRayOff());
    EXPECT(src.snapshot().state == xrayworx::State::Ready);
    EXPECT(static_cast<bool>(src.disconnect().get()));
}

} // namespace

int main() {
    testConnectLifecycleAndErrors();
    testStartUpParametersAndEmission();
    testFaultsAccessAndCancel();
    testCancelMaintenanceFallbackAndStaleCarryover();
    testUrgentOffCancelsQueuedXRayOnBeforeBackendExecution();
    if (gFailures != 0) {
        std::cerr << "CoreTests FAILED with " << gFailures << " error(s)\n";
        return 1;
    }
    std::cout << "CoreTests PASSED\n";
    return 0;
}
