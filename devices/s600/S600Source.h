#pragma once

#include "DeviceInterfaces.h"

#include <memory>
#include <string>

namespace ct::acq {

struct S600SourceOptions {
    bool useRealHardware = false;
    std::string expectedSerial = "SIM-S600-001";
    int commandSettleMs = 10;
};

// Section 2.1 & 9.3: 600kV High-Energy X-Ray Source adapter with independent
// Small / Large focal spot power envelopes and strict hardware confirmation gate.
class S600Source final : public IXRaySource {
public:
    explicit S600Source(S600SourceOptions options = {});
    ~S600Source() override;

    SourceId sourceId() const noexcept override { return SourceId::S600; }
    SourceSnapshot snapshot() const override;

    CommandResult connect() override;
    CommandResult disconnect() override;

    CommandResult configure(double kv, double microAmp,
                            const CommandRequest &req) override;
    CommandResult selectFocus(FocalSpot spot,
                              const CommandRequest &req) override;
    CommandResult prepare(const CommandRequest &req) override;
    CommandResult runMaintenance(SourceMaintenanceKind kind,
                                 const CommandRequest &req) override;

    CommandResult requestXRayOn(const CommandRequest &req) override;
    CommandResult requestXRayOff(std::uint64_t commandId = 0) override;
    CommandResult resetFault(const CommandRequest &req) override;
    void setBeamAdmissionExecutor(BeamAdmissionExecutor executor) override;

    // Test & fault injection
    void injectUnconfirmedXRayOff(bool unknownFeedback);
    void injectFocusFeedbackFailure(bool fail);
    void injectHardwareFault(const std::string &reason);
    void injectUnauthorizedEmissionForTest(bool rogueOn);
    void setConfigureHookForTest(std::function<void()> hook);
    void setXRayOnSettleHookForTest(std::function<void()> hook);
    std::uint64_t xrayOnRequestCountForTest() const noexcept;
    std::uint64_t backendXRayOnExecutionCountForTest() const noexcept;
    std::uint64_t xrayOnSettlementCountForTest() const noexcept;
    std::uint64_t offGenerationForTest() const noexcept;
    std::uint64_t queueEnqueueSeqForTest() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
