#pragma once
#include "Types.h"

namespace varex4343he {
// Invoked exclusively by Detector's worker. Polling must be nonblocking or
// bounded. Native vendor calls may themselves block until the SDK's timeout.
class VAREX4343HE_API Backend {
public:
    virtual ~Backend() = default;
    virtual Result connect(const ConnectionOptions &, DeviceInfo &) = 0;
    virtual Result disconnect() = 0;
    virtual Result query(DeviceInfo &) = 0;
    virtual Result configure(const AcquisitionOptions &, DeviceInfo &) = 0;
    virtual Result setCorrections(const Corrections &) = 0;
    virtual Result start(const AcquisitionOptions &) = 0;
    virtual Result pollFrame(std::optional<Frame> &) = 0;
    virtual Result trigger() = 0;
    virtual Result stop() = 0;
    virtual Result beginCalibration(const CalibrationOptions &) = 0;
    virtual Result pollCalibration(CalibrationProgress &) = 0;
    virtual Result confirmXRay(bool enabled) = 0;
    virtual Result cancelCalibration() = 0;
    virtual Result exportTemplate(TemplateKind, const std::filesystem::path &) = 0;
    virtual Result importTemplate(TemplateKind, const std::filesystem::path &) = 0;
};
VAREX4343HE_API std::unique_ptr<Backend> makeVcpBackend();
VAREX4343HE_API std::unique_ptr<Backend> makeSimulatedBackend(SimulatedOptions options = {});
} // namespace varex4343he
