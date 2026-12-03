#include <xrayworx/Source.h>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <chrono>
#include <filesystem>
#include <iostream>
#include <string>

namespace {

int gFailures = 0;

void expect(bool cond, const char *expr, int line) {
    if (!cond) {
        std::cerr << "FAIL line " << line << ": " << expr << "\n";
        ++gFailures;
    }
}

#define EXPECT(x) expect((x), #x, __LINE__)

struct FakeApi {
    HMODULE mod = nullptr;
    void (*reset)() = nullptr;
    void (*configure)(int, int, int, int) = nullptr;
    void (*triggerFlashover)(int) = nullptr;
    void (*clearFlashover)() = nullptr;
    void (*dropXrayReady)() = nullptr;
    void (*setAccess)(int, int) = nullptr;
    void (*setIfaceErr)(unsigned long) = nullptr;
    int (*activeSinks)() = nullptr;

    bool load(const std::filesystem::path &dllPath) {
        mod = LoadLibraryW(dllPath.c_str());
        if (!mod) return false;
        reset = reinterpret_cast<decltype(reset)>(GetProcAddress(mod, "FakeComReset"));
        configure = reinterpret_cast<decltype(configure)>(GetProcAddress(mod, "FakeComConfigure"));
        triggerFlashover = reinterpret_cast<decltype(triggerFlashover)>(
            GetProcAddress(mod, "FakeComTriggerFlashover"));
        clearFlashover = reinterpret_cast<decltype(clearFlashover)>(
            GetProcAddress(mod, "FakeComClearFlashoverLock"));
        dropXrayReady = reinterpret_cast<decltype(dropXrayReady)>(
            GetProcAddress(mod, "FakeComDropXrayReady"));
        setAccess = reinterpret_cast<decltype(setAccess)>(
            GetProcAddress(mod, "FakeComSetAccessRights"));
        setIfaceErr = reinterpret_cast<decltype(setIfaceErr)>(
            GetProcAddress(mod, "FakeComSetInterfaceError"));
        activeSinks = reinterpret_cast<decltype(activeSinks)>(
            GetProcAddress(mod, "FakeComGetActiveSinkCount"));
        return reset && configure && triggerFlashover && clearFlashover &&
               dropXrayReady && setAccess && setIfaceErr && activeSinks;
    }

    ~FakeApi() {
        if (mod) FreeLibrary(mod);
    }
};

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        std::cerr << "Usage: xrayworx_com_tests <path-to-FakeComServer.dll>\n";
        return 2;
    }
    const std::filesystem::path dllPath(argv[1]);
    FakeApi fake;
    if (!fake.load(dllPath)) {
        std::cerr << "Failed to load FakeComServer DLL: " << dllPath << "\n";
        return 2;
    }

    // 1. Missing DLL fails cleanly with SdkUnavailable
    {
        xrayworx::Source src(xrayworx::makeComBackend());
        xrayworx::ConnectionOptions opt;
        opt.inprocServerDll = dllPath.parent_path() / "does_not_exist.dll";
        auto res = src.connect(opt).get();
        EXPECT(!res);
        EXPECT(res.code == xrayworx::ErrorCode::SdkUnavailable);
    }

    // 2. Unregistered ProgID fails cleanly without touching registry
    {
        xrayworx::Source src(xrayworx::makeComBackend());
        xrayworx::ConnectionOptions opt;
        opt.comProgId = "XRAYWorXBaseCOM.NonExistentProgId.Test";
        auto res = src.connect(opt).get();
        EXPECT(!res);
        EXPECT(res.code == xrayworx::ErrorCode::SdkUnavailable);
    }

    // 3. TubeInterfaceError during initialization fails connect with ErrorInfo text
    {
        fake.reset();
        fake.configure(1, 1, 0, 0);
        xrayworx::Source src(xrayworx::makeComBackend());
        xrayworx::ConnectionOptions opt;
        opt.inprocServerDll = dllPath;
        opt.connectTimeout = std::chrono::milliseconds(1000);
        auto res = src.connect(opt).get();
        EXPECT(!res);
        EXPECT(res.code == xrayworx::ErrorCode::SdkError);
        EXPECT(res.nativeCode == 4201);
        EXPECT(res.message.find("Fake PLC error #4201") != std::string::npos);
        EXPECT(fake.activeSinks() == 0);
    }

    // 4. Full COM contract: delayed Init event, single-session mutex, StartUp,
    //    SmartRefresh +10kV check, SetParameters, XRayOn/XrayReady, Flashover,
    //    Access rights, Unconfirmed XRayOff, and zero leaked COM sinks on disconnect.
    {
        fake.reset();
        fake.configure(1, 0, 0, 0);

        xrayworx::Source src(xrayworx::makeComBackend());
        xrayworx::ConnectionOptions opt;
        opt.inprocServerDll = dllPath;
        opt.plcIpAddress = "10.20.30.40";
        opt.connectTimeout = std::chrono::milliseconds(2000);
        opt.commandTimeout = std::chrono::milliseconds(500);

        auto connRes = src.connect(opt).get();
        EXPECT(static_cast<bool>(connRes));

        // Process-wide single real COM session mutex
        {
            xrayworx::Source second(xrayworx::makeComBackend());
            auto secondRes = second.connect(opt).get();
            EXPECT(!secondRes);
            EXPECT(secondRes.code == xrayworx::ErrorCode::Busy);
        }

        auto snap = src.snapshot();
        EXPECT(snap.state == xrayworx::State::Ready);
        EXPECT(!snap.device.simulated);
        EXPECT(snap.device.serialNumber == "XRW-FAKE-300-99");
        EXPECT(snap.device.ipAddress == "10.20.30.40");
        EXPECT(snap.device.baseVersion == "1.7.4.0-FAKE");
        EXPECT(snap.device.plcVersion == "1.17.2.1-FAKE");
        EXPECT(snap.telemetry.confirmedXRayOff());
        EXPECT(fake.activeSinks() > 0);

        // XRayOn before StartUp rejected (TubeStates_WaitingForStartUp)
        EXPECT(!src.requestXRayOn().get());

        // StartUp via real COM ILimitableAutoCommandCOM
        xrayworx::MaintenanceOptions su;
        su.kind = xrayworx::AutoFunction::StartUp;
        su.timeout = std::chrono::milliseconds(2000);
        EXPECT(static_cast<bool>(src.runMaintenance(su).get()));
        EXPECT(src.snapshot().telemetry.startupCompleted);

        // SetParameters via real COM HighVoltage + TargetCurrent + XrayOutControl
        EXPECT(static_cast<bool>(src.setParameters({180.0, 220.0}).get()));
        EXPECT(src.snapshot().telemetry.demandKv == 180.0);
        EXPECT(src.snapshot().telemetry.demandCurrentMicroAmp == 220.0);

        // SmartRefresh +10 kV guard at 295 kV
        EXPECT(static_cast<bool>(src.setParameters({295.0, 100.0}).get()));
        xrayworx::MaintenanceOptions sr;
        sr.kind = xrayworx::AutoFunction::SmartRefresh;
        sr.timeout = std::chrono::milliseconds(2000);
        EXPECT(src.runMaintenance(sr).get().code == xrayworx::ErrorCode::InvalidArgument);

        EXPECT(static_cast<bool>(src.setParameters({180.0, 220.0}).get()));
        EXPECT(static_cast<bool>(src.runMaintenance(sr).get()));

        // XRayOn -> Emitting + XrayReady
        EXPECT(static_cast<bool>(src.requestXRayOn().get()));
        snap = src.snapshot();
        EXPECT(snap.state == xrayworx::State::Emitting);
        EXPECT(snap.telemetry.xrayActualOn.value_or(false));
        EXPECT(snap.telemetry.xrayReady);
        EXPECT(snap.telemetry.actualKv == 180.0);

        // Flashover event over real IConnectionPoint locks tube
        fake.triggerFlashover(1);
        EXPECT(static_cast<bool>(src.query().get()));
        snap = src.snapshot();
        EXPECT(snap.state == xrayworx::State::Faulted);
        EXPECT(snap.telemetry.flashoverCount == 1);
        EXPECT(snap.telemetry.isLockingXray);
        EXPECT(!src.resetFault().get());

        fake.clearFlashover();
        EXPECT(static_cast<bool>(src.resetFault().get()));
        EXPECT(src.snapshot().state == xrayworx::State::Ready);

        // Read-only access rejects setParameters & XRayOn
        fake.setAccess(1, 0);
        EXPECT(src.setParameters({120.0, 100.0}).get().code == xrayworx::ErrorCode::PermissionDenied);
        EXPECT(src.requestXRayOn().get().code == xrayworx::ErrorCode::PermissionDenied);
        fake.setAccess(1, 1);

        // Acknowledged-only XRayOn times out (never falsely succeeds)
        fake.configure(0, 0, 1, 0);
        EXPECT(src.requestXRayOn().get().code == xrayworx::ErrorCode::Timeout);
        fake.configure(0, 0, 0, 0);

        // Normal XRayOn + unreadable XRayOff feedback leaves state unknown
        EXPECT(static_cast<bool>(src.requestXRayOn().get()));
        fake.configure(0, 0, 0, 1);
        auto offFail = src.requestXRayOff().get();
        EXPECT(!offFail);
        EXPECT(!src.snapshot().telemetry.xrayActualOn.has_value());
        fake.configure(0, 0, 0, 0);
        EXPECT(static_cast<bool>(src.requestXRayOff().get()));
        EXPECT(src.snapshot().telemetry.confirmedXRayOff());

        // P1-06: Urgent requestXRayOff preempts a slow ack-only XRayOn over real COM
        fake.configure(0, 0, 1, 0);
        auto pendingOn = src.requestXRayOn();
        const auto tPreempt0 = std::chrono::steady_clock::now();
        auto urgentOff = src.requestXRayOff().get();
        const auto preemptMs = std::chrono::duration_cast<std::chrono::milliseconds>(
                                   std::chrono::steady_clock::now() - tPreempt0).count();
        EXPECT(static_cast<bool>(urgentOff));
        EXPECT(preemptMs < 400);
        EXPECT(!pendingOn.get());
        fake.configure(0, 0, 0, 0);

        // Disconnect must unadvise and release EVERY COM sink
        EXPECT(static_cast<bool>(src.disconnect().get()));
        EXPECT(src.snapshot().state == xrayworx::State::Disconnected);
        EXPECT(fake.activeSinks() == 0);
    }

    if (gFailures != 0) {
        std::cerr << "ComContractTests FAILED with " << gFailures << " error(s)\n";
        return 1;
    }
    std::cout << "ComContractTests PASSED\n";
    return 0;
}
