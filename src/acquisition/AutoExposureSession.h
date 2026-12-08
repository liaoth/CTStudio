#pragma once
#include "AutoExposure.h"
#include <filesystem>

namespace ct::acq {
class DeviceManager;
class CalibrationCatalog;
class AlarmAuditService;

// Owned by AcquisitionService. All hardware operations run on this session's
// worker and share DeviceManager's exclusive lease and independent safety gate.
class AutoExposureSession final {
public:
    AutoExposureSession(DeviceManager &,CalibrationCatalog &,AlarmAuditService &,
                        std::filesystem::path projectRoot);
    ~AutoExposureSession();
    aeos::Snapshot snapshot() const;
    bool active() const;
    CommandResult prepare(const aeos::Request &, bool appendPosition = false);
    CommandResult setRegions(aeos::Regions regions);
    CommandResult movePreparation(double angleDeg);
    CommandResult refreshPreparation();
    CommandResult start();
    CommandResult verifyPosition(const QString &positionId, bool userConfirmedPosition);
    CommandResult applyRecommendation(bool userConfirmedUnchanged);
    void cancel(const QString &reason = QStringLiteral("用户取消"));
    bool waitUntilStopped(std::chrono::milliseconds timeout);
    void setOnChanged(std::function<void()>);
    void setProjectRoot(std::filesystem::path);
    void setWriteFailureForTest(bool);
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
