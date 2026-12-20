#pragma once

#include "acquisition/AcquisitionRuntime.h"

#include <QDialog>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>

class QCheckBox;
class QComboBox;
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

class Varex4343Dialog final : public QDialog {
    Q_OBJECT
public:
    explicit Varex4343Dialog(acq::AcquisitionRuntime *runtime,
                             QWidget *parent = nullptr);
    ~Varex4343Dialog() override;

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
                    bool logToTemplateOutput = false,
                    bool refreshDiagnostics = false);
    acq::D4343AdapterOptions buildOptionsFromUi() const;
    void loadOptionsToUi();
    void runLocalDiagnostics();
    void appendLogLine(const QString &line);

    acq::AcquisitionRuntime *runtime_ = nullptr;
    std::shared_ptr<std::atomic<bool>> alive_ = std::make_shared<std::atomic<bool>>(true);
    std::atomic<bool> opInFlight_{false};
    std::thread opWorker_;
    bool workDirManuallyEdited_ = false;
    std::uint64_t lastModesRevision_ = ~std::uint64_t{0};

    // Hero Header Bar
    QFrame *heroBar_ = nullptr;
    QLabel *led_ = nullptr;
    QLabel *modeChip_ = nullptr;
    QLabel *stateChip_ = nullptr;
    QLabel *heroMetaLabel_ = nullptr;
    QPushButton *connectBtn_ = nullptr;
    QPushButton *refreshBtn_ = nullptr;

    QTabWidget *tabs_ = nullptr;

    // Tab 0: Connection & Diagnostics
    QCheckBox *realHardwareCheck_ = nullptr;
    QLineEdit *sdkDirEdit_ = nullptr;
    QPushButton *sdkBrowseBtn_ = nullptr;
    QPushButton *sdkDetectBtn_ = nullptr;
    QLineEdit *configDirEdit_ = nullptr;
    QPushButton *configBrowseBtn_ = nullptr;
    QLineEdit *workDirEdit_ = nullptr;
    QPushButton *workBrowseBtn_ = nullptr;
    QPushButton *workAutoBtn_ = nullptr;
    QSpinBox *timeoutSpin_ = nullptr;
    QFrame *editLockCallout_ = nullptr;
    QLabel *editLockHint_ = nullptr;
    QPushButton *diagnoseBtn_ = nullptr;
    QPushButton *applyConfigBtn_ = nullptr;
    QTableWidget *diagTable_ = nullptr;
    QTableWidget *modesTable_ = nullptr;

    // Tab 1: Hardware Calibration (KPI Tiles + 3-Step Workflow + Split Control)
    QFrame *calModeTile_ = nullptr;
    QLabel *calModeVal_ = nullptr;
    QLabel *calModeSub_ = nullptr;
    QFrame *calStatusTile_ = nullptr;
    QLabel *calStatusVal_ = nullptr;
    QLabel *calStatusSub_ = nullptr;
    QFrame *calOffsetTile_ = nullptr;
    QLabel *calOffsetVal_ = nullptr;
    QLabel *calOffsetSub_ = nullptr;
    QFrame *calGainTile_ = nullptr;
    QLabel *calGainVal_ = nullptr;
    QLabel *calGainSub_ = nullptr;

    QFrame *stepPill1_ = nullptr;
    QFrame *stepPill2_ = nullptr;
    QFrame *stepPill3_ = nullptr;

    QSpinBox *calFramesSpin_ = nullptr;
    QPushButton *startOffsetBtn_ = nullptr;
    QPushButton *startGainBtn_ = nullptr;
    QPushButton *cancelCalBtn_ = nullptr;
    QFrame *calCallout_ = nullptr;
    QLabel *calGuidanceLabel_ = nullptr;
    QLabel *calStageLabel_ = nullptr;
    QProgressBar *calProgressBar_ = nullptr;
    QPushButton *confirmXRayOnBtn_ = nullptr;
    QPushButton *confirmXRayOffBtn_ = nullptr;

    // Tab 2: Calibration Templates
    QComboBox *templateKindCombo_ = nullptr;
    QLineEdit *templateDirEdit_ = nullptr;
    QPushButton *templateBrowseBtn_ = nullptr;
    QPushButton *exportTemplateBtn_ = nullptr;
    QPushButton *importTemplateBtn_ = nullptr;
    QPlainTextEdit *templateLog_ = nullptr;
};

} // namespace ct
