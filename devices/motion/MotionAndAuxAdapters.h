#pragma once

#include "DeviceInterfaces.h"
#include "OpcUaMotionController.h"

#include <memory>

namespace ct::acq {

struct MotionAdapterOptions {
    bool useRealHardware = false;
    MotionEnvelope envelope{};
    int simulatedStepDelayMs = 4;
    std::optional<OpcUaMotionOptions> opcUa;
};

// Section 3.1, 3.2, 3.3 & 6.2: 7-Axis Motion Controller (TR/TX/TY/DX/DY/DZ/SZ)
// with shared-carriage dual-device collision envelope, SZ/DZ synchronized
// trajectory, and TR hardware encoder trigger generator.
class MotionControllerAdapter final : public IMotionController {
public:
    explicit MotionControllerAdapter(MotionAdapterOptions options = {});
    ~MotionControllerAdapter() override;

    MotionSnapshot snapshot() const override;
    AxisConfig axisConfig(AxisId id) const override;
    CommandResult setAxisConfig(const AxisConfig &cfg) override;

    CommandResult connect() override;
    CommandResult disconnect() override;

    CommandResult setAxisEnabled(AxisId axis, bool enabled,
                                 const CommandRequest &req) override;
    CommandResult homeAxis(AxisId axis, const CommandRequest &req) override;
    CommandResult jogStart(AxisId axis, int direction, double speed,
                           const CommandRequest &req) override;
    CommandResult jogStop(AxisId axis) override;
    void renewJogIntent(AxisId axis) override;
    CommandResult moveAbsolute(AxisId axis, double targetPos,
                               double speed,
                               const CommandRequest &req) override;
    CommandResult moveRelative(AxisId axis, double delta,
                               double speed,
                               const CommandRequest &req) override;
    CommandResult moveTrModulo(double angleDeg, double speed,
                               const CommandRequest &req) override;
    CommandResult moveAxesSimultaneous(
        const std::vector<std::pair<AxisId, double>> &targets, double speed,
        const CommandRequest &req) override;

    CommandResult prepareSzDzTrajectory(const SzDzLinkageTrajectory &traj,
                                        const CommandRequest &req) override;
    CommandResult startSzDzTrajectory(HardwareTriggerCallback onLineTrigger,
                                      const CommandRequest &req) override;

    CommandResult prepareTrContinuousScan(const TrContinuousTriggerPlan &plan,
                                          const CommandRequest &req) override;
    CommandResult startTrContinuousScan(HardwareTriggerCallback onAngleTrigger,
                                        const CommandRequest &req) override;

    CommandResult startFreeRunningMove(const FreeRunningMove &, const CommandRequest &) override;
    CommandResult stopAll(bool emergency = false) override;
    CommandResult resetFault(const CommandRequest &req) override;
    CommandResult setManualSzDzCoupling(bool enabled, const CommandRequest &req, std::uint64_t confirmExistingEpoch = 0) override;
    void setPlcSafetyCallback(std::function<void(const MotionSnapshot &)> callback);
    std::optional<OpcUaMotionOptions> currentOpcUaOptions() const;
    CommandResult reconfigureOpcUa(std::optional<OpcUaMotionOptions> opcUa);

    // Fault injection for T04 / T10 / T11 / P0-3
    void injectSzDzSyncDeviation(double extraErrorMm);
    void injectAxisFault(AxisId axis, const std::string &faultCode);
    void injectUnconfirmedStop(bool unconfirmed);
    void setStopAllHookForTest(std::function<void()> hook);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
    std::unique_ptr<OpcUaMotionController> opcUa_;
};

// Section 3.2: COL600 Tungsten Beam Collimator (independent of radiation door!)
class CollimatorAdapter final : public ICollimator {
public:
    explicit CollimatorAdapter(bool useRealHardware = false);
    ~CollimatorAdapter() override;

    CollimatorSnapshot snapshot() const override;
    CommandResult connect() override;
    CommandResult disconnect() override;
    CommandResult setAperture(double horizontalMm, double verticalMm,
                              const CommandRequest &req) override;
    CommandResult stop() override;
    CommandResult resetFault(const CommandRequest &req) override;

    void injectFeedbackFailure(bool fail);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// Section 3.2: FILTER300 Discrete Filter Wheel / Slot Changer
class FilterChangerAdapter final : public IFilterChanger {
public:
    explicit FilterChangerAdapter(bool useRealHardware = false);
    ~FilterChangerAdapter() override;

    FilterSnapshot snapshot() const override;
    CommandResult connect() override;
    CommandResult disconnect() override;
    CommandResult selectSlot(int slotIndex, const CommandRequest &req) override;
    CommandResult resetFault(const CommandRequest &req) override;

    void attachMotionController(IMotionController *motion, double tgSpeedDegPerSec = 5.0);
    void injectSlotJam(bool jammed);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
