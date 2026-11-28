#pragma once

#include "DeviceInterfaces.h"

#include <memory>

namespace ct::acq {

// Section 6.2 & 7.3: Read-only Safety Interlock & PLC IO Monitor (ISafetyMonitor).
class SafetyMonitorAdapter final : public ISafetyMonitor {
public:
    explicit SafetyMonitorAdapter(bool useRealHardware = false);
    ~SafetyMonitorAdapter() override;

    InterlockSnapshot snapshot() const override;
    CommandResult connect() override;
    CommandResult disconnect() override;
    void setEventCallback(InterlockEventCallback callback) override;

    // Simulation & fault-injection triggers for T21
    void setDoorClosedAndLocked(bool closed);
    void setEmergencyStopReleased(bool released);
    void setCoolingOk(bool ok);
    void setDualSourceHardwareInterlockOk(bool ok);
    void injectStaleState(bool stale);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
