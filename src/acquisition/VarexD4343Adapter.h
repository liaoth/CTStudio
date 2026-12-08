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

    // Simulation fault-injection hooks for T12 / T17 / T20
    bool simFailConnect = false;
    std::uint64_t simDisconnectAfterFrames = 0;
    bool simLoseFrame = false;
    bool simStallFrames = false;
    bool simSynthesizePhantom = true;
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
    CommandResult stop(std::uint64_t commandId = 0) override;

    std::optional<ImageFrame> pollFrame(std::chrono::milliseconds timeout) override;
    std::optional<LineBlock> pollLineBlock(std::chrono::milliseconds timeout) override;

    CommandResult runInternalCalibration(bool gainCalibration,
                                         int frameCount,
                                         const CommandRequest &req) override;
    CommandResult confirmCalibrationXRay(bool xrayOn) override;

    // Test & fault-injection helpers
    void setSimulatedPhantomContext(double kv, double microAmp, double angleDeg,
                                   bool calibratedExposureModel = false);
    void setSimulateStaleSnapshot(bool stale);
    void setSimLoseFrameForTest(bool lose);
    std::size_t currentQueuedBytes() const;
    CommandResult setUnsupportedExposureTimeForTest(std::chrono::microseconds us);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
