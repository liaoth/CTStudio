#include <xrayworx/Backend.h>

namespace xrayworx {
namespace {

class ComUnavailable final : public Backend {
    static Result unavailable(const char *op) {
        return Result::failure(
            ErrorCode::Unsupported, op,
            "Built without XRAYWORX_SDK_ROOT; real X-COM backend unavailable");
    }

public:
    Result connect(const ConnectionOptions &, DeviceInfo &, Telemetry &) override {
        return unavailable("connect");
    }
    Result disconnect() override { return Result::success(); }
    Result poll(DeviceInfo &, Telemetry &, MaintenanceProgress &) override {
        return unavailable("poll");
    }
    Result setParameters(const DemandParameters &, Telemetry &) override {
        return unavailable("setParameters");
    }
    Result startMaintenance(const MaintenanceOptions &, MaintenanceProgress &,
                            Telemetry &) override {
        return unavailable("startMaintenance");
    }
    Result cancelMaintenance(MaintenanceProgress &, Telemetry &) override {
        return unavailable("cancelMaintenance");
    }
    Result requestXRayOn(Telemetry &) override { return unavailable("requestXRayOn"); }
    Result requestXRayOff(Telemetry &) override { return Result::success(); }
    Result resetFault(Telemetry &) override { return unavailable("resetFault"); }
};

} // namespace

std::unique_ptr<Backend> makeComBackend() {
    return std::make_unique<ComUnavailable>();
}

bool isComBackendAvailable() noexcept {
    return false;
}

} // namespace xrayworx
