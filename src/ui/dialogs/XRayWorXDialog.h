#pragma once

#include "acquisition/AcquisitionRuntime.h"

#include <QDialog>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFrame;
class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QProgressBar;
class QPushButton;
class QSpinBox;
class QTabWidget;
class QTableWidget;

namespace ct {

class XRayWorXDialog final : public QDialog {
    Q_OBJECT
public:
    explicit XRayWorXDialog(acq::AcquisitionRuntime *runtime,
                            QWidget *parent = nullptr);
    ~XRayWorXDialog() override;

    void refreshFromRuntime();
    void selectTab(int index);

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<void(int)> onOpenDeviceManagement;

protected:
    void closeEvent(QCloseEvent *event) override;

private:
    void runAsyncOp(const QString &busyMessage,
                    std::function<acq::CommandResult()> work,
                    const QString &successMessage,
                    bool refreshDiagnostics = false,
                    bool isMaintOrBeam = false);
    void triggerEmergencyBeamOff(bool cancelMaintenance);
    acq::S300XComOptions buildOptionsFromUi() const;
    void loadOptionsToUi();
    void runLocalDiagnostics();
    void appendLogLine(const QString &line);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> opInFlight_{false};
    std::atomic<bool> maintOrBeamInFlight_{false};
    std::atomic<bool> emergencyInFlight_{false};
    std::thread opWorker_;
    std::thread emergencyWorker_;
    bool syncedInitialPlcParams_ = false;

    // Hero Header Bar
    QFrame *heroBar_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *modeChip_ = nullptr;
    QLabel *accessChip_ = nullptr;
    QLabel *beamHeroChip_ = nullptr;
    QLabel *heroMetaLabel_ = nullptr;
    QPushButton *connectBtn_ = nullptr;
    QPushButton *refreshBtn_ = nullptr;
    QPushButton *headerBeamOffBtn_ = nullptr;

    QTabWidget *tabs_ = nullptr;

    // Tab 0: Connection & Diagnostics
    QCheckBox *realComCheck_ = nullptr;
    QLineEdit *plcIpEdit_ = nullptr;
    QPushButton *detectIpBtn_ = nullptr;
    QLineEdit *progIdEdit_ = nullptr;
    QSpinBox *connectTimeoutSpin_ = nullptr;
    QSpinBox *commandTimeoutSpin_ = nullptr;
    QSpinBox *maintTimeoutSpin_ = nullptr;
    QCheckBox *tubeInterlockOptInCheck_ = nullptr;
    QFrame *editLockCallout_ = nullptr;
    QLabel *editLockHint_ = nullptr;
    QPushButton *diagnoseBtn_ = nullptr;
    QPushButton *applyConfigBtn_ = nullptr;
    QTableWidget *diagTable_ = nullptr;

    // Tab 1: Telemetry & Parameter Control (KPI Tiles + Subsystem Chips + Split Control)
    QFrame *hvTile_ = nullptr;
    QLabel *hvValue_ = nullptr;
    QLabel *hvSub_ = nullptr;
    QFrame *curTile_ = nullptr;
    QLabel *curValue_ = nullptr;
    QLabel *curSub_ = nullptr;
    QFrame *pwrTile_ = nullptr;
    QLabel *pwrValue_ = nullptr;
    QLabel *pwrSub_ = nullptr;
    QFrame *stateTile_ = nullptr;
    QLabel *stateValue_ = nullptr;
    QLabel *stateSub_ = nullptr;

    QLabel *interlockChip_ = nullptr;
    QLabel *vacuumChip_ = nullptr;
    QLabel *coolingChip_ = nullptr;
    QLabel *flashoverChip_ = nullptr;
    QLabel *accessDetailChip_ = nullptr;

    QLabel *envelopeLabel_ = nullptr;
    QComboBox *controlModeCombo_ = nullptr;
    QDoubleSpinBox *kvSpin_ = nullptr;
    QDoubleSpinBox *uaSpin_ = nullptr;
    QDoubleSpinBox *powerSpin_ = nullptr;
    QPushButton *applyParamsBtn_ = nullptr;
    QPushButton *syncParamsBtn_ = nullptr;

    QFrame *emissionCallout_ = nullptr;
    QLabel *emissionGateNote_ = nullptr;
    QPushButton *manualBeamOnBtn_ = nullptr;
    QPushButton *manualBeamOffBtn_ = nullptr;
    QPushButton *faultResetBtn_ = nullptr;

    // Tab 2: Maintenance & Safety
    QTableWidget *actionsTable_ = nullptr;
    QComboBox *maintKindCombo_ = nullptr;
    QCheckBox *limitedKvCheck_ = nullptr;
    QDoubleSpinBox *limitedKvSpin_ = nullptr;
    QPushButton *startMaintBtn_ = nullptr;
    QPushButton *cancelMaintBtn_ = nullptr;
    QLabel *maintStageLabel_ = nullptr;
    QProgressBar *maintProgressBar_ = nullptr;
    QPlainTextEdit *activityLog_ = nullptr;
};

} // namespace ct
