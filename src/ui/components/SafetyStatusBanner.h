#pragma once

#include <QFrame>
#include <QString>

#include <functional>

class QLabel;
class QPushButton;

namespace ct {
class PlcStatusStrip;

namespace acq {
class AcquisitionRuntime;
}

namespace ui {
class SmoothTransitionHelper;
}

class SafetyStatusBanner final : public QFrame {
    Q_OBJECT
public:
    explicit SafetyStatusBanner(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);

    void refreshFromRuntime();
    void detachRuntime();
    void setBusyFlags(bool beamOffBusy, bool faultResetBusy);
    QString bannerState() const;
    QPushButton *beamOffButton() const;
    QPushButton *faultResetButton() const;
    QPushButton *roleButton() const;
    QPushButton *lockButton() const;

    std::function<void()> onRequestBeamOff;
    std::function<void()> onRequestFaultReset;
    std::function<void()> onRequestSwitchAccount;
    std::function<void()> onRequestLockSession;

protected:
    void paintEvent(QPaintEvent *event) override;
    bool event(QEvent *event) override;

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
    PlcStatusStrip *plcStatus_ = nullptr;
    QLabel *stateLabel_ = nullptr;
    QLabel *readoutLabel_ = nullptr;
    QLabel *detailLabel_ = nullptr;
    QPushButton *roleButton_ = nullptr;
    QPushButton *lockBtn_ = nullptr;
    QPushButton *faultResetBtn_ = nullptr;
    QPushButton *beamOffBtn_ = nullptr;

    QString currentBannerState_ = QStringLiteral("idle");
    ui::SmoothTransitionHelper *statePulse_ = nullptr;
    double pulseAlpha_ = 0.0;
    bool beamOffBusy_ = false;
    bool faultResetBusy_ = false;
    bool refreshing_ = false;
};

} // namespace ct
