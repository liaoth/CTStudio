#pragma once

#include "acquisition/AcquisitionRuntime.h"
#include "ui/components/AsyncPanelCommand.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>
#include <optional>
#include <thread>

class QCheckBox;
class QComboBox;
class QDoubleSpinBox;
class QFrame;
class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;
class QLineEdit;
class QToolButton;
class QAction;

namespace ct {
class PlcStatusStrip;

// Right Dock: Active Pair Switcher + Dual X-Ray Source Control (S300 / S600)
class SourceControlPanel final : public QWidget {
    Q_OBJECT
public:
    explicit SourceControlPanel(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);
    ~SourceControlPanel() override;
    void refreshFromRuntime();
    void requestWarmup();
    void detachRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<bool(acq::PairId)> onRequestPairSwitch;
    std::function<void()> onOpenS300Center;

private:
    void runAsyncOp(const QString &busyMessage,
                    std::function<acq::CommandResult()> work,
                    const QString &successMessage,
                    bool isMaintenance = false);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    detail::panels::AsyncPanelCommand asyncOp_;
    std::atomic<bool> emergencyInFlight_{false};
    std::thread emergencyWorker_;
    std::optional<acq::SourceId> lastSourceId_;
    int lastSyncedFilterSlot_ = 0;
    bool filterInitialSynced_ = false;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QComboBox *pairCombo_ = nullptr;
    QPushButton *switchBtn_ = nullptr;
    QFrame *readoutTile_ = nullptr;
    QLabel *actualKvUaLabel_ = nullptr;
    QLabel *beamChip_ = nullptr;
    QLabel *accessChip_ = nullptr;
    QLabel *healthChip_ = nullptr;
    QLabel *interlockChip_ = nullptr;
    QLabel *warningNote_ = nullptr;
    QWidget *focusRowWidget_ = nullptr;
    QComboBox *focusCombo_ = nullptr;
    QDoubleSpinBox *kvSpin_ = nullptr;
    QDoubleSpinBox *uaSpin_ = nullptr;
    QPushButton *applyParamBtn_ = nullptr;
    QPushButton *warmupBtn_ = nullptr;
    QPushButton *xrayOffBtn_ = nullptr;
    QPushButton *FaultResetBtn_ = nullptr;
    QFrame *filterCard_ = nullptr;
    QComboBox *filterCombo_ = nullptr;
    QLabel *filterActualChip_ = nullptr;
    QPushButton *filterApplyBtn_ = nullptr;
};

// Right Dock: Active Detector (D4343 / DLINE) + Calibration + Context-Sensitive Collimator (COL600)
class DetectorAuxPanel final : public QWidget {
    Q_OBJECT
public:
    explicit DetectorAuxPanel(acq::AcquisitionRuntime *runtime,
                              QWidget *parent = nullptr);
    ~DetectorAuxPanel() override;
    void refreshFromRuntime();
    void detachRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<void()> onOpenVarexCenter;

private:
    void runAsyncOp(const QString &busyMessage,
                    std::function<acq::CommandResult()> work,
                    const QString &successMessage);
    void startCalibrationWorkflow(bool doOffset, bool doGain, bool doDefect,
                                  const QString &label);
    acq::DetectorConfigureParams buildDirectConfigureParams(std::uint64_t targetCount,
                                                            acq::QueuePolicy policy) const;
    void syncSelectedModeConstraints(const acq::DetectorSnapshot &ds,
                                     bool useSnapshotTrigger = false);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    detail::panels::AsyncPanelCommand asyncOp_;
    std::atomic<bool> calCancelRequested_{false};
    std::uint64_t lastD4343Revision_ = ~std::uint64_t{0};
    std::optional<acq::PairId> lastAuxPair_;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QFrame *detSummaryTile_ = nullptr;
    QLabel *detSummaryLabel_ = nullptr;
    QLabel *detStateChip_ = nullptr;
    QLabel *detCountsLabel_ = nullptr;
    QFrame *varexCard_ = nullptr;
    QComboBox *detModeCombo_ = nullptr;
    QDoubleSpinBox *detRateSpin_ = nullptr;
    QComboBox *detTriggerCombo_ = nullptr;
    QCheckBox *corrOffsetCheck_ = nullptr;
    QCheckBox *corrGainCheck_ = nullptr;
    QCheckBox *corrDefectCheck_ = nullptr;
    QPushButton *detApplyCfgBtn_ = nullptr;
    QSpinBox *captureFramesSpin_ = nullptr;
    QPushButton *grabFramesBtn_ = nullptr;
    QPushButton *livePreviewBtn_ = nullptr;
    QPushButton *stopCaptureBtn_ = nullptr;
    QPushButton *radTriggerBtn_ = nullptr;
    QFrame *calCard_ = nullptr;
    QPushButton *calAllBtn_ = nullptr;
    QPushButton *calOffsetBtn_ = nullptr;
    QPushButton *calGainBtn_ = nullptr;
    QPushButton *calDefectBtn_ = nullptr;
    QPushButton *calCancelBtn_ = nullptr;
    QLabel *calStatusLabel_ = nullptr;
    QLabel *detStatusNote_ = nullptr;
    QFrame *colCard_ = nullptr;
    QDoubleSpinBox *colHorizSpin_ = nullptr;
    QDoubleSpinBox *colVertSpin_ = nullptr;
    QLabel *colActualChip_ = nullptr;
    QPushButton *colApplyBtn_ = nullptr;
};

// Right Dock: 7-Axis Motion Control (TR/TX/TY/DX/DY/DZ/SZ) with Safe Jog
class MotionControlPanel final : public QWidget {
    Q_OBJECT
public:
    explicit MotionControlPanel(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);
    ~MotionControlPanel() override;
    void refreshFromRuntime();
    void detachRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void runAsyncOp(const QString &busyMessage,
                    std::function<acq::CommandResult()> work,
                    const QString &successMessage);
    void stopActiveJog();
    void releaseLocalControls();
    void selectMotionAxis(int row);
    void setMotionMode(int mode);
    void saveMotionInputs();
    void loadMotionInputs();
    bool motionInput(double &value) const;

    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> opInFlight_{false};
    std::atomic<bool> stopInFlight_{false};
    std::thread opWorker_;
    std::thread stopWorker_;
    std::optional<acq::AxisId> activeJogAxis_;
    std::shared_ptr<std::atomic<bool>> jogIntent_;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QTableWidget *axesTable_ = nullptr;
    acq::AxisId selectedAxis_=acq::AxisId::TR;
    int motionMode_=0;
    bool loadingInputs_=false;
    QString lastOperationError_;
    std::uint64_t connectionEpoch_=0;
    bool motionWasConnected_=false;
    std::array<double,10> axisSpeeds_{};
    std::array<QString,10> axisTargets_{};
    std::array<QString,10> axisDeltas_{};
    QLabel *selectedAxisLabel_=nullptr;
    QLabel *inputLabel_=nullptr;
    QLineEdit *valueEdit_=nullptr;
    QWidget *valueRow_=nullptr;
    QWidget *jogRow_=nullptr;
    std::array<QToolButton *,3> modeButtons_{};
    QLabel *detailsLabel_=nullptr;
    QAction *homeAction_=nullptr;
    QPushButton *ctInitBtn_ = nullptr;
    QPushButton *couplingBtn_ = nullptr;
    QPushButton *resetFaultBtn_ = nullptr;
    QDoubleSpinBox *speedSpin_ = nullptr;
    QPushButton *moveBtn_ = nullptr;
    QPushButton *jogNegBtn_ = nullptr;
    QPushButton *jogPosBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;
    QPushButton *axisStopBtn_ = nullptr;
    QLabel *motionDetail_ = nullptr;
    PlcStatusStrip *plcStatus_ = nullptr;
};

// Right Dock: DR / CT 4-Workflow Scan Recipe & Execution Control
class AreaCtFields;
class ScanRecipePanel final : public QWidget {
    Q_OBJECT
public:
    explicit ScanRecipePanel(acq::AcquisitionRuntime *runtime,
                             QWidget *parent = nullptr);
    void refreshFromRuntime();
    void detachRuntime() { runtime_ = nullptr; }
    void rememberPreview(const acq::PreviewImagePacket &packet);
    acq::ScanRecipe buildRecipeFromUi(bool live = false) const;
    void setExposureParameters(const acq::aeos::Profile &,const acq::aeos::Candidate &);

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *stateBadge_ = nullptr;
    AreaCtFields *areaFields_ = nullptr;
    bool freeRunningSelected() const;
    QComboBox *kindCombo_ = nullptr, *syncCombo_ = nullptr;
    QLabel *flightInfo_ = nullptr;
    QDoubleSpinBox *kvSpin_ = nullptr;
    QDoubleSpinBox *uaSpin_ = nullptr;
    QSpinBox *countSpin_ = nullptr;
    QSpinBox *avgSpin_ = nullptr;
    QDoubleSpinBox *spanSpin_ = nullptr;
    QSpinBox *discardSpin_ = nullptr;
    QLabel *preflightLabel_ = nullptr;
    QPushButton *snapshotBtn_ = nullptr, *recordBtn_ = nullptr;
    QLabel *geometryLabel_ = nullptr, *recordLabel_ = nullptr;
    QDoubleSpinBox *trSpeed_ = nullptr, *trStart_ = nullptr;
    QComboBox *direction_ = nullptr;
    QLineEdit *partName_ = nullptr;
    QPushButton *startBtn_ = nullptr;
    QPushButton *pauseBtn_ = nullptr;
    QPushButton *resumeBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;

    // Preflight deduplication cache (prevents redundant validation during polling)
    bool preflightDirty_ = true;
    std::optional<acq::aeos::Profile> exposureProfile_;
    std::optional<acq::aeos::Candidate> exposureCandidate_;
    bool lastPreflightPassed_ = false;
    QString lastPreflightKey_;
    qint64 lastPreflightCheckMs_ = 0;
};

// Bottom Dock: Live Alarm Center (Acknowledge vs Hardware Reset separated!)
class AlarmPanel final : public QWidget {
    Q_OBJECT
public:
    explicit AlarmPanel(acq::AcquisitionRuntime *runtime = nullptr,
                        QWidget *parent = nullptr);
    ~AlarmPanel() override;
    void refreshFromRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> opInFlight_{false};
    std::thread opWorker_;
    QTableWidget *table_ = nullptr;
    QLabel *countLabel_ = nullptr;
    QPushButton *resetBtn_ = nullptr;
};

// Bottom Dock: Live Scan Run & Task Queue (No static DEMO placeholders!)
class TaskQueuePanel final : public QWidget {
    Q_OBJECT
public:
    explicit TaskQueuePanel(acq::AcquisitionRuntime *runtime = nullptr,
                            QWidget *parent = nullptr);
    void refreshFromRuntime();

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QTableWidget *table_ = nullptr;
    QLabel *summaryLabel_ = nullptr;
};

} // namespace ct
