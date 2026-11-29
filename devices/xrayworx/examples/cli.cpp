#include <xrayworx/Source.h>

#include <cstdlib>
#include <iostream>
#include <string>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <objbase.h>
#endif

namespace {

void printUsage() {
    std::cout
        << "Usage: xrayworx_cli <command> [options]\n"
        << "Commands:\n"
        << "  diagnose           Inspect local COM registration (no connection)\n"
        << "  info               Connect and display identity, limits and telemetry\n"
        << "  startup            Run StartUp auto-function\n"
        << "  refresh            Run Refresh (or SmartRefresh with --smart)\n"
        << "  demo-cycle         Simulated StartUp -> SetParams -> XRayOn -> XRayOff\n"
        << "Options:\n"
        << "  --real             Use real X-COM COM backend (default: simulator)\n"
        << "  --ip <addr>        PLC IP address (empty uses DefaultIpAddress)\n"
        << "  --progid <id>      COM ProgID (default: XRAYWorXBaseCOM.TubeLoaderCOM)\n"
        << "  --kv <val>         Demand voltage in kV (default: 120)\n"
        << "  --ua <val>         Demand current in uA (default: 150)\n"
        << "  --smart            Use SmartRefresh (+10 kV warmup check)\n";
}

int runDiagnose(const std::string &progId) {
#ifdef _WIN32
    CLSID clsid{};
    std::wstring wide(progId.begin(), progId.end());
    const HRESULT hr = CLSIDFromProgID(wide.c_str(), &clsid);
    if (FAILED(hr)) {
        std::cout << "COM ProgID '" << progId << "' NOT registered (HRESULT=0x"
                  << std::hex << static_cast<unsigned long>(hr) << std::dec << ")\n";
        return 1;
    }
    LPOLESTR clsidStr = nullptr;
    if (SUCCEEDED(StringFromCLSID(clsid, &clsidStr)) && clsidStr) {
        std::wcout << L"Registered CLSID: " << clsidStr << L"\n";
        CoTaskMemFree(clsidStr);
    }
    return 0;
#else
    (void)progId;
    std::cerr << "X-COM requires Windows\n";
    return 1;
#endif
}

} // namespace

int main(int argc, char **argv) {
    if (argc < 2) {
        printUsage();
        return 1;
    }

    const std::string cmd = argv[1];
    bool realMode = false;
    bool smart = false;
    xrayworx::ConnectionOptions conn;
    double kv = 120.0;
    double ua = 150.0;

    for (int i = 2; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--real") {
            realMode = true;
        } else if (arg == "--smart") {
            smart = true;
        } else if (arg == "--ip" && i + 1 < argc) {
            conn.plcIpAddress = argv[++i];
        } else if (arg == "--progid" && i + 1 < argc) {
            conn.comProgId = argv[++i];
        } else if (arg == "--kv" && i + 1 < argc) {
            kv = std::strtod(argv[++i], nullptr);
        } else if (arg == "--ua" && i + 1 < argc) {
            ua = std::strtod(argv[++i], nullptr);
        } else {
            std::cerr << "Unknown argument: " << arg << "\n";
            printUsage();
            return 2;
        }
    }

    if (cmd == "diagnose") {
        return runDiagnose(conn.comProgId);
    }

    if (cmd == "demo-cycle" && realMode) {
        std::cerr << "Refusing to run demo-cycle with --real (radiation safety guard).\n";
        return 2;
    }

    xrayworx::Source source(
        realMode ? xrayworx::makeComBackend() : xrayworx::makeSimulatedBackend());
    auto res = source.connect(conn).get();
    if (!res) {
        std::cerr << "Connect failed [" << res.operation << "]: " << res.message
                  << " (native=" << res.nativeCode << ")\n";
        return 1;
    }

    const auto snap = source.snapshot();
    std::cout << "Connected: serial=" << snap.device.serialNumber
              << " ip=" << snap.device.ipAddress
              << " base=" << snap.device.baseVersion
              << " plc=" << snap.device.plcVersion
              << " simulated=" << (snap.device.simulated ? "true" : "false") << "\n"
              << "Limits: kV=[" << snap.device.limits.minKv << ", "
              << snap.device.limits.maxKv << "] uA=["
              << snap.device.limits.minCurrentMicroAmp << ", "
              << snap.device.limits.maxCurrentMicroAmp << "] maxW="
              << snap.device.limits.maxPowerWatts << "\n";

    int exitCode = 0;
    if (cmd == "startup") {
        xrayworx::MaintenanceOptions mo;
        mo.kind = xrayworx::AutoFunction::StartUp;
        res = source.runMaintenance(mo).get();
        if (!res) {
            std::cerr << "StartUp failed: " << res.message << "\n";
            exitCode = 1;
        } else {
            std::cout << "StartUp completed.\n";
        }
    } else if (cmd == "refresh") {
        xrayworx::MaintenanceOptions mo;
        mo.kind = smart ? xrayworx::AutoFunction::SmartRefresh
                        : xrayworx::AutoFunction::Refresh;
        res = source.runMaintenance(mo).get();
        if (!res) {
            std::cerr << "Refresh failed: " << res.message << "\n";
            exitCode = 1;
        } else {
            std::cout << "Refresh completed.\n";
        }
    } else if (cmd == "demo-cycle") {
        xrayworx::MaintenanceOptions mo;
        mo.kind = xrayworx::AutoFunction::StartUp;
        if (!(res = source.runMaintenance(mo).get())) {
            std::cerr << "StartUp failed: " << res.message << "\n";
            exitCode = 1;
        } else {
            xrayworx::DemandParameters dp;
            dp.kv = kv;
            dp.currentMicroAmp = ua;
            if (!(res = source.setParameters(dp).get())) {
                std::cerr << "setParameters failed: " << res.message << "\n";
                exitCode = 1;
            } else if (!(res = source.requestXRayOn().get())) {
                std::cerr << "XRayOn failed: " << res.message << "\n";
                exitCode = 1;
            } else {
                const auto emitting = source.snapshot();
                std::cout << "Emitting: actualKv=" << emitting.telemetry.actualKv
                          << " actualUa=" << emitting.telemetry.actualCurrentMicroAmp
                          << " xrayReady=" << (emitting.telemetry.xrayReady ? "true" : "false")
                          << "\n";
                if (!(res = source.requestXRayOff().get())) {
                    std::cerr << "XRayOff failed: " << res.message << "\n";
                    exitCode = 1;
                } else {
                    std::cout << "Confirmed X-Ray OFF.\n";
                }
            }
        }
    } else if (cmd != "info") {
        std::cerr << "Unknown command: " << cmd << "\n";
        exitCode = 2;
    }

    (void)source.disconnect().get();
    return exitCode;
}
