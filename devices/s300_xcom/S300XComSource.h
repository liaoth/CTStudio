#pragma once

#include "DeviceInterfaces.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace ct::acq {

struct S300DiagnosticItem {
    std::string key;
    bool ok = false;
    std::string detail;
};

struct S300DiagnosticReport {
    bool comBackendCompiled = false;
    bool progIdRegistered = false;
    bool ready = false;
    std::string detectedDefaultIp;
    std::string registeredClsid;
    std::vector<S300DiagnosticItem> items;
};

struct S300XComOptions {
    bool useRealCom = false;
    std::string comProgId = "XRAYWorXBaseCOM.TubeLoaderCOM";
    std::string plcIpAddress; // Empty uses DefaultIpAddress->Ip
    std::string expectedSerial = "SIM-XRW300-001";
    std::filesystem::path defaultDataPath;
    std::filesystem::path appDataPath;
    std::filesystem::path userDataPath;
    bool keepDefaultLogging = true;
    std::filesystem::path inprocServerDll; // Optional reg-free / offline test COM DLL
    double maxAllowedKv = 300.0;
    double maxAllowedMicroAmp = 1000.0;
    double maxPowerWatts = 300.0;
    int commandSettleMs = 15; // Fast deterministic settle for simulated PLC
    int connectTimeoutMs = 15000;
    int commandTimeoutMs = 10000;
    int maintenanceTimeoutMs = 300000;
    // Explicit opt-in (default false): preserves strict R01 unless an Engineer/Admin
    // explicitly confirms that the X-RAY WorX PLC hardware safety interlock loop protects
    // the bench while no separate SafetyMonitor hardware adapter is connected.
    bool allowTubeInterlockWithoutSafetyIo = false;
};

// Section 9.1: X-RAY WorX 300kV microfocus source adapter bridging XRayWorX::Core
// (which owns the dedicated Windows STA COM worker thread with message pump).
class S300XComSource final : public IXRaySource {
public:
    explicit S300XComSource(S300XComOptions options = {});
    ~S300XComSource() override;

    static std::string detectLocalXComDefaultIp();
    static std::filesystem::path detectLocalXComInstallDir();
    static S300DiagnosticReport diagnoseOptions(const S300XComOptions &options);

    S300XComOptions currentOptions() const;
    CommandResult updateOptions(S300XComOptions options);

    SourceId sourceId() const noexcept override { return SourceId::S300; }
    SourceSnapshot snapshot() const override;

    CommandResult connect() override;
    CommandResult disconnect() override;
    CommandResult query() override;

    CommandResult configure(double kv, double microAmp,
                            const CommandRequest &req) override;
    CommandResult configureAdvanced(double kv, double microAmp,
                                    std::optional<double> targetPowerWatts,
                                    SourceOutControlMode controlMode,
                                    const CommandRequest &req) override;
    CommandResult selectFocus(FocalSpot spot,
                              const CommandRequest &req) override;
    CommandResult prepare(const CommandRequest &req) override;
    CommandResult runMaintenance(SourceMaintenanceKind kind,
                                 const CommandRequest &req) override;
    CommandResult runMaintenanceWithOptions(SourceMaintenanceKind kind,
                                            std::optional<double> limitedKv,
                                            const CommandRequest &req) override;
    CommandResult cancelMaintenance(std::uint64_t commandId = 0) override;

    CommandResult requestXRayOn(const CommandRequest &req) override;
    CommandResult requestXRayOff(std::uint64_t commandId = 0) override;
    std::future<CommandResult> beginXRayOff(std::uint64_t commandId) override;
    CommandResult resetFault(const CommandRequest &req) override;
    void setBeamAdmissionExecutor(BeamAdmissionExecutor executor) override;

    // Contract & fault-injection controls for T04 / T08 / T09 / T21
    void injectFlashover(bool lockXray = true);
    void clearFlashoverLock();
    void injectXrayReadyDrop();
    void injectUnconfirmedXRayOff(bool unknownFeedback);
    void injectAccessRights(bool readAccess, bool writeAccess);
    void injectCommandAcknowledgeOnly(bool ackOnly);
    void injectStaleState(bool stale);
    void injectUnauthorizedEmissionForTest(bool rogueOn);
    void setXRayOffHookForTest(std::function<void()> hook);
    void setSnapshotOverrideForTest(std::function<void(SourceSnapshot &)> hook);
    void setSetParametersHookForTest(std::function<void()> hook);
    std::uint64_t xrayOnRequestCountForTest() const noexcept;
    std::uint64_t backendXRayOnExecutionCountForTest() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
