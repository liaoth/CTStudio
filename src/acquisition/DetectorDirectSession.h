#pragma once

#include "AlarmAuditService.h"
#include "DeviceManager.h"
#include "DomainTypes.h"

#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>

namespace ct::acq {

struct PreviewImagePacket;

struct DirectCaptureSnapshot {
    bool active = false;
    bool stopping = false;
    DetectorId detectorId = DetectorId::D4343;
    int modeId = 0;
    TriggerMode trigger = TriggerMode::FreeRunning;
    std::uint64_t targetFrames = 0; // 0 = continuous preview
    std::uint64_t receivedFrames = 0;
    double measuredFps = 0.0;
    bool softwareTriggerSupported = false;
    ErrorInfo lastError;
    std::optional<ImageFrame> latestFrame;
};

// Standalone detector-only acquisition session (zero QWidget dependency).
// Holds DeviceManager exclusive detector lease (allowXRay=false, allowMotion=false)
// so single-frame, finite-frame, RAD software-triggered, and live dark/preview
// captures stay strictly mutually exclusive with formal ScanRecipe runs and calibration.
class DetectorDirectSession final {
public:
    using PreviewCallback = std::function<void(PreviewImagePacket)>;
    using StateCallback = std::function<void()>;

    DetectorDirectSession(DeviceManager &devices,
                          AlarmAuditService &alarms,
                          PreviewCallback onPreview = {},
                          StateCallback onStateChanged = {});
    ~DetectorDirectSession();

    DetectorDirectSession(const DetectorDirectSession &) = delete;
    DetectorDirectSession &operator=(const DetectorDirectSession &) = delete;

    CommandResult startCapture(DetectorId id,
                               const DetectorConfigureParams &params,
                               const std::string &captionPrefix = "Detector Direct");
    CommandResult triggerSoftwareExposure();
    // P0-1: Non-blocking cancellation for E-Stop/shutdown so hardware beam-off and motion-stop
    // proceed immediately without waiting on detector worker thread join().
    // When externalDetectorStop is true, the caller (e.g. DeviceManager::emergencyStopAll)
    // owns the single authoritative det->stop() RPC so no duplicate detector stop is issued.
    void requestStopAsync(const std::string &reason = "Emergency stop",
                          bool externalDetectorStop = false);
    CommandResult stopCapture(const std::string &reason = "Operator stopped detector capture");

    bool isActive() const;
    DirectCaptureSnapshot snapshot() const;
    bool waitUntilIdle(std::chrono::milliseconds timeout = std::chrono::milliseconds(5000));

    void setPreviewCallback(PreviewCallback cb);
    void setStateChangedCallback(StateCallback cb);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
