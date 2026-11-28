#include <varex4343he/Backend.h>
namespace varex4343he {
namespace {
class Unavailable final : public Backend {
    static Result unavailable() { return Result::failure(ErrorCode::Unsupported, "VCP", "Built without VAREX_SDK_ROOT; real SDK backend unavailable"); }
public:
    Result connect(const ConnectionOptions&, DeviceInfo&) override { return unavailable(); }
    Result disconnect() override { return {}; }
    Result query(DeviceInfo&) override { return unavailable(); }
    Result configure(const AcquisitionOptions&, DeviceInfo&) override { return unavailable(); }
    Result setCorrections(const Corrections&) override { return unavailable(); }
    Result start(const AcquisitionOptions&) override { return unavailable(); }
    Result pollFrame(std::optional<Frame>&) override { return unavailable(); }
    Result trigger() override { return unavailable(); }
    Result stop() override { return {}; }
    Result beginCalibration(const CalibrationOptions&) override { return unavailable(); }
    Result pollCalibration(CalibrationProgress&) override { return unavailable(); }
    Result confirmXRay(bool) override { return unavailable(); }
    Result cancelCalibration() override { return {}; }
    Result exportTemplate(TemplateKind, const std::filesystem::path&) override { return unavailable(); }
    Result importTemplate(TemplateKind, const std::filesystem::path&) override { return unavailable(); }
};
}
std::unique_ptr<Backend> makeVcpBackend() { return std::make_unique<Unavailable>(); }
}
