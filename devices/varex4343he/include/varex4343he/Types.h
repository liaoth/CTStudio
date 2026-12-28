#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>
#include <utility>
#include "Export.h"

namespace varex4343he {
enum class ErrorCode { None, InvalidArgument, InvalidState, Unsupported, Busy,
    SdkUnavailable, SdkError, Timeout, Canceled, Disconnected, BufferOverflow,
    FrameLost, IoError, TemplateMismatch, InternalError };
struct Result {
    ErrorCode code = ErrorCode::None;
    int nativeCode = 0;
    std::string operation;
    std::string message;
    explicit operator bool() const noexcept { return code == ErrorCode::None; }
    static Result success() { return {}; }
    static Result failure(ErrorCode code, std::string operation, std::string message,
                          int nativeCode = 0) {
        return {code, nativeCode, std::move(operation), std::move(message)};
    }
};
enum class State { Disconnected, Connecting, Ready, Acquiring, Calibrating, Faulted };
enum class Trigger { FreeRunning, Software, External };
enum class QueuePolicy { Lossless, LatestPreview };
enum class CalibrationKind { Offset, Gain };
enum class CalibrationStage { Idle, Preparing, AwaitingXRayOn, FlatField,
    AwaitingXRayOff, DarkField, Completed, Canceled, Failed };
enum class TemplateKind { Offset, Gain, Defect };
struct Corrections { bool offset = true; bool gain = true; bool defect = true; };
struct ModeInfo {
    int id = 0;
    std::string description;
    int width = 0;
    int height = 0;
    int binX = 0; // Zero means not reported by the SDK.
    int binY = 0;
    int validBits = 16;
    double maximumFrameRate = 0;
    bool continuous = false;
    std::vector<Trigger> triggers;
    double analogGain = 0; // SDK-reported, selected via mode, not an independent setter.
    double nominalFrameRate = 0;
};
struct CalibrationStatus {
    bool available = false; // get_cal_info succeeded; does not certify image quality.
    int nativeCode = 0;
    double offsetMedian = 0, gainMedian = 0;
    std::uint64_t vendorTimestamp = 0;
};
struct DeviceInfo {
    std::string identity;
    std::string description;
    std::string sdkVersion;
    std::vector<ModeInfo> modes;
    int selectedMode = 0;
    CalibrationStatus calibration;
};
struct ConnectionOptions {
    std::filesystem::path sdkDirectory;
    std::filesystem::path configurationDirectory;
    std::filesystem::path workingDirectory;
    std::chrono::milliseconds timeout{30000};
};
struct AcquisitionOptions {
    int mode = 0;
    double frameRate = 1;
    Trigger trigger = Trigger::FreeRunning;
    std::uint64_t frameCount = 1; // Zero requests continuous acquisition.
    std::size_t queueFrames = 8;
    std::size_t queueBytes = 256 * 1024 * 1024;
    QueuePolicy queuePolicy = QueuePolicy::Lossless;
    std::chrono::milliseconds frameTimeout{10000};
    std::optional<int> binX, binY; // Must match the selected mode.
    std::optional<double> analogGain; // Must match the selected mode.
    std::optional<std::chrono::microseconds> exposureTime; // Unsupported by this SDK adapter.
    std::size_t sdkRingBytes = 0; // Independent SDK cap, zero inherits the caller's queue budget.
    bool switchablePreview = false;
    bool recoverReceiveOverflow = false;
};
enum class PixelFormat { Mono16LittleEndian };
enum class TimestampSource { HostReceipt };
struct Frame {
    std::uint64_t sequence = 0;
    int width = 0;
    int height = 0;
    std::size_t strideBytes = 0;
    int validBits = 16;
    // Mono16 pixels and a host receipt timestamp, not an exposure timestamp.
    std::chrono::system_clock::time_point receivedAt;
    std::shared_ptr<const std::vector<std::uint16_t>> pixels;
    PixelFormat pixelFormat = PixelFormat::Mono16LittleEndian;
    TimestampSource timestampSource = TimestampSource::HostReceipt;
    bool recordingOverflowAfter = false; // Last contiguous frame before receive overflow.
    // Stamped by backend frame construction, before queueing or consumer delays.
    std::chrono::steady_clock::time_point receivedMonotonic = std::chrono::steady_clock::now();
};
struct CalibrationOptions {
    CalibrationKind kind = CalibrationKind::Offset;
    int frames = 16;
    std::chrono::milliseconds stageTimeout{120000};
};
struct CalibrationProgress {
    CalibrationStage stage = CalibrationStage::Idle;
    int completedFrames = 0;
    int totalFrames = 0;
};
struct Statistics {
    std::uint64_t receivedFrames = 0;
    std::uint64_t deliveredFrames = 0;
    std::uint64_t droppedFrames = 0;
    std::size_t queuedFrames = 0;
    std::size_t queuedBytes = 0;
    std::size_t peakQueuedFrames = 0;
    std::uint64_t lastSequence = 0;
    bool recording = false;
};
struct Snapshot {
    State state = State::Disconnected;
    DeviceInfo device;
    AcquisitionOptions acquisition;
    CalibrationProgress calibration;
    Statistics statistics;
    Result lastError;
};
enum class EventKind { StateChanged, CalibrationProgress, Error };
struct Event {
    EventKind kind = EventKind::StateChanged;
    State state = State::Disconnected;
    CalibrationProgress calibration;
    Result result;
};
struct SimulatedOptions {
    bool failConnect = false;
    std::uint64_t disconnectAfterFrames = 0;
    bool stallFrames = false;
    bool stallCalibration = false;
    bool rejectTemplateImport = false;
    bool loseFrame = false;
};
} // namespace varex4343he
