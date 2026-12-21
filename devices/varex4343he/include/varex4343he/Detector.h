#pragma once
#include "Backend.h"
#include <future>

namespace varex4343he {
class Detector final {
public:
    VAREX4343HE_API explicit Detector(std::unique_ptr<Backend> backend);
    VAREX4343HE_API ~Detector();
    Detector(const Detector &) = delete;
    Detector &operator=(const Detector &) = delete;
    VAREX4343HE_API std::future<Result> connect(ConnectionOptions options);
    VAREX4343HE_API std::future<Result> disconnect();
    VAREX4343HE_API std::future<Result> query();
    VAREX4343HE_API std::future<Result> configure(AcquisitionOptions options);
    VAREX4343HE_API std::future<Result> setCorrections(Corrections options);
    VAREX4343HE_API std::future<Result> start();
    VAREX4343HE_API std::future<Result> trigger();
    // Atomically select FIFO vs latest-only delivery and return the next sequence (zero on failure).
    VAREX4343HE_API std::uint64_t setLiveRecording(bool enabled);
    VAREX4343HE_API std::future<Result> stop();
    VAREX4343HE_API std::future<Result> calibrate(CalibrationOptions options);
    VAREX4343HE_API std::future<Result> confirmXRay(bool enabled);
    VAREX4343HE_API std::future<Result> cancel();
    VAREX4343HE_API std::future<Result> exportTemplate(TemplateKind kind, std::filesystem::path package);
    VAREX4343HE_API std::future<Result> importTemplate(TemplateKind kind, std::filesystem::path package);
    VAREX4343HE_API Snapshot snapshot() const;
    VAREX4343HE_API std::optional<Frame> waitFrame(std::chrono::milliseconds timeout);
    VAREX4343HE_API std::optional<Event> waitEvent(std::chrono::milliseconds timeout);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
} // namespace varex4343he
