#include <varex4343he/Backend.h>
#include <fstream>
#include <algorithm>

namespace varex4343he {
namespace {
class SimulatedBackend final : public Backend {
public:
    explicit SimulatedBackend(SimulatedOptions options) : options_(options) {}
    Result connect(const ConnectionOptions &, DeviceInfo &info) override {
        if (options_.failConnect) return fail(ErrorCode::Disconnected, "simulated connection failure");
        connected_ = true;
        return query(info);
    }
    Result disconnect() override { connected_ = acquiring_ = calibrating_ = false; return {}; }
    Result query(DeviceInfo &info) override {
        if (!connected_) return fail(ErrorCode::Disconnected, "not connected");
        info = {"simulated-4343he", "Simulated detector (not physical specifications)", "simulation-1",
            {{0, "Simulated 64 x 48", 64, 48, 1, 1, 16, 100, true,
               {Trigger::FreeRunning, Trigger::Software, Trigger::External}},
             {1, "Simulated 32 x 24", 32, 24, 2, 2, 16, 100, true,
               {Trigger::FreeRunning, Trigger::Software, Trigger::External}}}, acquisition_.mode};
        return {};
    }
    Result configure(const AcquisitionOptions &options, DeviceInfo &info) override {
        acquisition_ = options;
        return query(info);
    }
    Result setCorrections(const Corrections &) override { return {}; }
    Result start(const AcquisitionOptions &options) override {
        acquisition_ = options;
        acquiring_ = true;
        sequence_ = 0;
        triggers_ = 0;
        nextFrame_ = std::chrono::steady_clock::now();
        return {};
    }
    Result pollFrame(std::optional<Frame> &frame) override {
        frame.reset();
        if (!acquiring_ || options_.stallFrames) return {};
        if (options_.disconnectAfterFrames && sequence_ >= options_.disconnectAfterFrames)
            return fail(ErrorCode::Disconnected, "simulated cable disconnect");
        if (options_.loseFrame) return fail(ErrorCode::FrameLost, "simulated SDK ring overrun");
        if (acquisition_.trigger != Trigger::FreeRunning && triggers_ == 0) return {};
        const auto now = std::chrono::steady_clock::now();
        if (now < nextFrame_) return {};
        if (acquisition_.trigger != Trigger::FreeRunning) --triggers_;
        // A free-running panel keeps its own cadence. Poll jitter must not
        // accumulate as clock drift or produce a burst after a long pause.
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / acquisition_.frameRate));
        if (acquisition_.trigger == Trigger::FreeRunning && period.count() > 0) {
            nextFrame_ += period * (1 + (now - nextFrame_) / period);
        } else {
            nextFrame_ = now + period;
        }
        const int width = acquisition_.mode == 0 ? 64 : 32;
        const int height = acquisition_.mode == 0 ? 48 : 24;
        auto pixels = std::make_shared<std::vector<std::uint16_t>>(width * height);
        ++sequence_;
        for (std::size_t i = 0; i < pixels->size(); ++i)
            (*pixels)[i] = static_cast<std::uint16_t>((i + sequence_) % 65536);
        frame = Frame{sequence_, width, height, static_cast<std::size_t>(width * 2), 16,
            std::chrono::system_clock::now(), std::move(pixels)};
        return {};
    }
    Result trigger() override { ++triggers_; return {}; }
    Result stop() override { acquiring_ = false; return {}; }
    Result beginCalibration(const CalibrationOptions &options) override {
        calibration_ = options;
        calibrating_ = true;
        progress_ = {options.kind == CalibrationKind::Gain ? CalibrationStage::AwaitingXRayOn
                                                        : CalibrationStage::DarkField,
                     0, options.frames};
        return {};
    }
    Result pollCalibration(CalibrationProgress &progress) override {
        if (calibrating_ && !options_.stallCalibration &&
            (progress_.stage == CalibrationStage::FlatField || progress_.stage == CalibrationStage::DarkField)) {
            if (++progress_.completedFrames >= calibration_.frames) {
                if (progress_.stage == CalibrationStage::FlatField)
                    progress_.stage = CalibrationStage::AwaitingXRayOff;
                else { progress_.stage = CalibrationStage::Completed; calibrating_ = false; }
            }
        }
        progress = progress_;
        return {};
    }
    Result confirmXRay(bool enabled) override {
        if ((enabled && progress_.stage != CalibrationStage::AwaitingXRayOn) ||
            (!enabled && progress_.stage != CalibrationStage::AwaitingXRayOff))
            return fail(ErrorCode::InvalidState, "unexpected X-ray confirmation");
        progress_.stage = enabled ? CalibrationStage::FlatField : CalibrationStage::DarkField;
        progress_.completedFrames = 0;
        return {};
    }
    Result cancelCalibration() override {
        calibrating_ = false;
        progress_.stage = CalibrationStage::Canceled;
        return {};
    }
    Result exportTemplate(TemplateKind kind, const std::filesystem::path &file) override {
        std::ofstream output(file, std::ios::binary | std::ios::trunc);
        output << "SIMULATED-TEMPLATE " << static_cast<int>(kind) << '\n';
        if (!output) return fail(ErrorCode::IoError, "cannot export simulated template");
        return {};
    }
    Result importTemplate(TemplateKind kind, const std::filesystem::path &file) override {
        if (options_.rejectTemplateImport) return fail(ErrorCode::SdkError, "simulated template reload failure");
        std::ifstream input(file, std::ios::binary);
        std::string magic;
        int storedKind = -1;
        input >> magic >> storedKind;
        if (!input || magic != "SIMULATED-TEMPLATE" || storedKind != static_cast<int>(kind))
            return fail(ErrorCode::TemplateMismatch, "invalid simulated template");
        return {};
    }
private:
    static Result fail(ErrorCode code, const char *message) { return Result::failure(code, "simulation", message); }
    SimulatedOptions options_;
    bool connected_ = false, acquiring_ = false, calibrating_ = false;
    AcquisitionOptions acquisition_;
    CalibrationOptions calibration_;
    CalibrationProgress progress_;
    std::uint64_t sequence_ = 0;
    unsigned triggers_ = 0;
    std::chrono::steady_clock::time_point nextFrame_;
};
}
std::unique_ptr<Backend> makeSimulatedBackend(SimulatedOptions options) {
    return std::make_unique<SimulatedBackend>(options);
}
} // namespace varex4343he
