#pragma once

#include "DeviceInterfaces.h"

#include <memory>
#include <string>

namespace ct::acq {

struct DLineAdapterOptions {
    bool useRealHardware = false;
    std::string expectedSerial = "SIM-DLINE-001";
    int linesPerBlock = 1;
};

// Section 2.1, 6.3, 8.3, 8.6 & 9.3: Linear Detector Array (LDA) adapter
// producing per-line associated LineBlocks while preserving multi-row layout.
class DLineDetector final : public IDetector {
public:
    explicit DLineDetector(DLineAdapterOptions options = {});
    ~DLineDetector() override;

    DetectorId detectorId() const noexcept override { return DetectorId::DLINE; }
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

    // Fault injection for T13 / T16 / T17
    void setSimulatedSourceFlux(double kv, double microAmp);
    void injectMissingLineOnce();
    void injectDuplicateSequenceOnce();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
