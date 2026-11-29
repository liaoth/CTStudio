#pragma once

#include "acquisition/AcquisitionRuntime.h"

#include <QList>
#include <QString>
#include <QStringList>
#include <QWidget>

class QComboBox;
class QDoubleSpinBox;
class QLabel;
class QPushButton;
class QSpinBox;
class QTableWidget;

namespace ct {

// Right Dock: Active Pair Switcher + Dual X-Ray Source Control (S300 / S600)
class SourceControlPanel final : public QWidget {
    Q_OBJECT
public:
    explicit SourceControlPanel(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);
    void refreshFromRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;
    std::function<bool(acq::PairId)> onRequestPairSwitch;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QLabel *activePairLabel_ = nullptr;
    QLabel *interlockLabel_ = nullptr;
    QComboBox *pairCombo_ = nullptr;
    QComboBox *viewSourceCombo_ = nullptr;
    QComboBox *focusCombo_ = nullptr;
    QDoubleSpinBox *kvSpin_ = nullptr;
    QDoubleSpinBox *uaSpin_ = nullptr;
    QLabel *actualKvUaLabel_ = nullptr;
    QLabel *xrayStateLabel_ = nullptr;
    QLabel *qualityLabel_ = nullptr;
    QLabel *flashoverLabel_ = nullptr;
    QPushButton *applyParamBtn_ = nullptr;
    QPushButton *warmupBtn_ = nullptr;
    QPushButton *xrayOffBtn_ = nullptr;
    QPushButton *FaultResetBtn_ = nullptr;
};

// Right Dock: Dual Detector (D4343 / DLINE) + Auxiliary Collimator & Filter
class DetectorAuxPanel final : public QWidget {
    Q_OBJECT
public:
    explicit DetectorAuxPanel(acq::AcquisitionRuntime *runtime,
                              QWidget *parent = nullptr);
    void refreshFromRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QLabel *detNameLabel_ = nullptr;
    QLabel *detModeLabel_ = nullptr;
    QLabel *detCountsLabel_ = nullptr;
    QLabel *detCalLabel_ = nullptr;
    QDoubleSpinBox *colHorizSpin_ = nullptr;
    QDoubleSpinBox *colVertSpin_ = nullptr;
    QLabel *colActualLabel_ = nullptr;
    QPushButton *colApplyBtn_ = nullptr;
    QComboBox *filterCombo_ = nullptr;
    QLabel *filterActualLabel_ = nullptr;
    QPushButton *filterApplyBtn_ = nullptr;
};

// Right Dock: 7-Axis Motion Control (TR/TX/TY/DX/DY/DZ/SZ) with Safe Jog
class MotionControlPanel final : public QWidget {
    Q_OBJECT
public:
    explicit MotionControlPanel(acq::AcquisitionRuntime *runtime,
                                QWidget *parent = nullptr);
    void refreshFromRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *identityBadge_ = nullptr;
    QTableWidget *axesTable_ = nullptr;
    QComboBox *axisCombo_ = nullptr;
    QDoubleSpinBox *targetSpin_ = nullptr;
    QDoubleSpinBox *speedSpin_ = nullptr;
    QPushButton *jogNegBtn_ = nullptr;
    QPushButton *jogPosBtn_ = nullptr;
};

// Right Dock: DR / CT 4-Workflow Scan Recipe & Execution Control
class ScanRecipePanel final : public QWidget {
    Q_OBJECT
public:
    explicit ScanRecipePanel(acq::AcquisitionRuntime *runtime,
                             QWidget *parent = nullptr);
    void refreshFromRuntime();
    acq::ScanRecipe buildRecipeFromUi() const;

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *stateBadge_ = nullptr;
    QComboBox *kindCombo_ = nullptr;
    QDoubleSpinBox *kvSpin_ = nullptr;
    QDoubleSpinBox *uaSpin_ = nullptr;
    QSpinBox *countSpin_ = nullptr;
    QSpinBox *avgSpin_ = nullptr;
    QDoubleSpinBox *spanSpin_ = nullptr;
    QSpinBox *discardSpin_ = nullptr;
    QLabel *preflightLabel_ = nullptr;
    QPushButton *startBtn_ = nullptr;
    QPushButton *pauseBtn_ = nullptr;
    QPushButton *resumeBtn_ = nullptr;
    QPushButton *stopBtn_ = nullptr;

    // Preflight deduplication cache (prevents redundant validation during polling)
    bool preflightDirty_ = true;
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
    void refreshFromRuntime();

    std::function<void(const QString &, bool)> onStatusFeedback;

private:
    acq::AcquisitionRuntime *runtime_ = nullptr;
    QTableWidget *table_ = nullptr;
    QLabel *countLabel_ = nullptr;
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
