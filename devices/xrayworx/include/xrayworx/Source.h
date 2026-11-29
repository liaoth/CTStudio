#pragma once

#include <chrono>
#include <future>
#include <memory>
#include <optional>

#include "Backend.h"

namespace xrayworx {

// Thread-safe X-RAY WorX source controller. All backend and COM operations execute
// sequentially on a dedicated Windows STA worker thread with Win32 message pump.
class XRAYWORX_API Source final {
public:
    explicit Source(std::unique_ptr<Backend> backend = makeSimulatedBackend());
    ~Source();
    Source(const Source &) = delete;
    Source &operator=(const Source &) = delete;

    std::future<Result> connect(ConnectionOptions options = {});
    std::future<Result> disconnect();
    std::future<Result> query();

    std::future<Result> setParameters(DemandParameters params);
    std::future<Result> runMaintenance(MaintenanceOptions options);
    std::future<Result> cancelMaintenance();

    std::future<Result> requestXRayOn();
    std::future<Result> requestXRayOff();
    std::future<Result> resetFault();

    Snapshot snapshot() const;
    std::optional<Event> waitEvent(std::chrono::milliseconds timeout);
    std::optional<Event> tryPopEvent();

private:
    struct Impl;
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4251)
#endif
    std::unique_ptr<Impl> impl_;
#ifdef _MSC_VER
#pragma warning(pop)
#endif
};

} // namespace xrayworx
