#pragma once

#include <QFrame>
#include <QString>

#include <functional>

class QLabel;
class QPushButton;

namespace ct {

namespace acq {
class AcquisitionRuntime;
}

class SafetyStatusBanner final : public QFrame {
    Q_OBJECT
public:
    explicit SafetyStatusBanner(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);

    void refreshFromRuntime();
    void setBusyFlags(bool beamOffBusy, bool faultResetBusy);
    QString bannerState() const;
    QPushButton *beamOffButton() const;
    QPushButton *faultResetButton() const;

    std::function<void()> onRequestBeamOff;
    std::function<void()> onRequestFaultReset;

private:
    void setDynamicPropertyIfChanged(QWidget *w, const char *name,
                                     const QString &value,
                                     bool *anyChanged = nullptr);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *emissionBadge_ = nullptr;
    QLabel *modeBadge_ = nullptr;
    QLabel *pairLabel_ = nullptr;
    QLabel *interlockBadge_ = nullptr;
    QLabel *stateLabel_ = nullptr;
    QLabel *readoutLabel_ = nullptr;
    QLabel *detailLabel_ = nullptr;
    QLabel *roleBadge_ = nullptr;
    QPushButton *faultResetBtn_ = nullptr;
    QPushButton *beamOffBtn_ = nullptr;

    QString currentBannerState_ = QStringLiteral("idle");
    bool beamOffBusy_ = false;
    bool faultResetBusy_ = false;
};

} // namespace ct
