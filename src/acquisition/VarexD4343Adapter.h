#pragma once

#include "DeviceInterfaces.h"

#include <filesystem>
#include <memory>

namespace ct::acq {

struct D4343AdapterOptions {
    bool useRealHardware = false;
    std::string expectedSerial = "SIM-4343HE-001";
    std::filesystem::path sdkDirectory;
    std::filesystem::path configDirectory;
    std::filesystem::path workDirectory;
    int connectTimeoutMs = 30000;

    // Simulation fault-injection hooks for T12 / T17 / T20
    bool simFailConnect = false;
    std::uint64_t simDisconnectAfterFrames = 0;
    bool simLoseFrame = false;
    bool simStallFrames = false;
    bool simSynthesizePhantom = true;
};

struct D4343DiagnosticItem {
    std::string check;
    bool ok = false;
    bool warning = false;
    std::string detail;
};

struct D4343DiagnosticReport {
    bool ready = false;
    bool vcpBackendCompiled = false;
    std::vector<D4343DiagnosticItem> items;
};

class VarexD4343Adapter final : public IDetector {
public:
    explicit VarexD4343Adapter(D4343AdapterOptions options = {});
    ~VarexD4343Adapter() override;

    DetectorId detectorId() const noexcept override { return DetectorId::D4343; }
    DetectorSnapshot snapshot() const override;

    CommandResult connect() override;
    CommandResult disconnect() override;

    CommandResult configure(const DetectorConfigureParams &params,
                            const CommandRequest &req) override;
    CommandResult prepare(const CommandRequest &req) override;
    CommandResult start(std::uint64_t acquisitionEpoch,
                        const CommandRequest &req) override;
    CommandResult softwareTrigger(const CommandRequest &req) override;
    CommandResult onHardwareTrigger(std::uint64_t triggerId,
                                    double encoderAngleDeg,
                                    double szMm,
                                    double dzMm) override;
    std::uint64_t setLiveRecording(std::uint64_t epoch, bool enabled) override;
    CommandResult stop(std::uint64_t commandId = 0) override;

    std::optional<ImageFrame> pollFrame(std::chrono::milliseconds timeout) override;
    std::optional<LineBlock> pollLineBlock(std::chrono::milliseconds timeout) override;

    CommandResult runInternalCalibration(bool gainCalibration,
                                         int frameCount,
                                         const CommandRequest &req) override;
    CommandResult confirmCalibrationXRay(bool xrayOn) override;

    CommandResult query() override;
    CommandResult setCorrections(bool offset, bool gain, bool defect,
                                 const CommandRequest &req) override;
    CommandResult cancelCalibration() override;
    CommandResult exportCalibrationTemplate(DetectorTemplateKind kind,
                                            const std::filesystem::path &packageDir,
                                            const CommandRequest &req) override;
    CommandResult importCalibrationTemplate(DetectorTemplateKind kind,
                                            const std::filesystem::path &packageDir,
                                            const CommandRequest &req) override;

    void setImageFolder(std::wstring folder);
    DetectorImageSource imageSource() const;
    bool saveImageProfile(const std::string &key,const DetectorImageProfile &profile) override;
    std::optional<DetectorImageMap> resolveImageMap(int width, int height) const override;
    D4343AdapterOptions options() const;
    CommandResult updateOptions(const D4343AdapterOptions &options);
    static D4343DiagnosticReport diagnoseOptions(const D4343AdapterOptions &options);
    static std::filesystem::path suggestedWorkingDirectory(
        const std::filesystem::path &baseRoot,
        const std::filesystem::path &configDir);

    // Test & fault-injection helpers
    void setSimulatedPhantomContext(double kv, double microAmp, double angleDeg,
                                   bool calibratedExposureModel = false);
    void setSimulateStaleSnapshot(bool stale);
    void setSimLoseFrameForTest(bool lose);
    std::size_t currentQueuedBytes() const;
    CommandResult setUnsupportedExposureTimeForTest(std::chrono::microseconds us);
    void setStopHookForTest(std::function<void()> hook);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
