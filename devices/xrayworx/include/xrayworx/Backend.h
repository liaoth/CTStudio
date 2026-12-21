#pragma once

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "Types.h"

namespace xrayworx {

class XRAYWORX_API SimulatedControl final {
public:
    SimulatedControl();
    ~SimulatedControl();

    void injectFlashover(bool lockXray = true);
    void clearFlashoverLock();
    void injectXrayReadyDrop();
    void injectUnconfirmedXRayOff(bool unknownFeedback);
    void injectAccessRights(bool readAccess, bool writeAccess);
    void injectCommandAcknowledgeOnly(bool ackOnly);
    void injectStaleState(bool stale);
    void injectUnauthorizedEmission(bool rogueOn);
    void injectInterlockOpen(bool open);
    void injectVacuumFault(bool fault);
    void injectTubeInterfaceError(std::uint32_t errorCode, std::string message);
    void setSetParametersHookForTest(std::function<void()> hook);
    std::uint64_t backendXRayOnExecutionCount() const noexcept;

    struct Impl;
    std::shared_ptr<Impl> impl() const noexcept { return impl_; }

private:
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::shared_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

class Backend {
public:
    virtual ~Backend() = default;

    // All methods are called strictly from Source's dedicated Windows STA COM thread.
    virtual Result connect(const ConnectionOptions &options,
                           DeviceInfo &info,
                           Telemetry &telemetry) = 0;
    virtual Result disconnect() = 0;
    virtual Result poll(DeviceInfo &info,
                        Telemetry &telemetry,
                        MaintenanceProgress &maintenance) = 0;

    virtual Result setParameters(const DemandParameters &params,
                                 Telemetry &telemetry) = 0;
    virtual Result startMaintenance(const MaintenanceOptions &options,
                                    MaintenanceProgress &maintenance,
                                    Telemetry &telemetry) = 0;
    virtual Result cancelMaintenance(MaintenanceProgress &maintenance,
                                     Telemetry &telemetry) = 0;

    virtual Result requestXRayOn(Telemetry &telemetry) = 0;
    virtual Result requestXRayOff(Telemetry &telemetry) = 0;
    virtual Result resetFault(Telemetry &telemetry) = 0;

    // Cooperative urgent-stop hook safe to call from any thread so an active
    // ramp-up/connect/parameter wait yields the STA thread immediately for XRayOff.
    virtual void requestInterrupt() noexcept {}
    virtual void clearInterrupt() noexcept {}

    // Live telemetry publication hook invoked from the STA thread during long-running
    // commands (e.g. HV ramp-up in requestXRayOn / setParameters) so watchdogs and UI
    // always observe fresh telemetry instead of waiting until the command returns.
    using TelemetryPublishCallback = std::function<void(const Telemetry &)>;
    virtual void setTelemetryPublishCallback(TelemetryPublishCallback) {}
};

XRAYWORX_API std::unique_ptr<Backend> makeSimulatedBackend(
    SimulatedOptions options = {},
    std::shared_ptr<SimulatedControl> *outControl = nullptr);

XRAYWORX_API std::unique_ptr<Backend> makeComBackend();
XRAYWORX_API bool isComBackendAvailable() noexcept;

} // namespace xrayworx
