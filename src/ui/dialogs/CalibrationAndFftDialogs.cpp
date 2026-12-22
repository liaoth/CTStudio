#include "ui/dialogs/AdvancedImageDialogs.h"
#include "i18n/TranslatorLoader.h"

#include "AppSettings.h"
#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageProcessingRuntime.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/ThemeManager.h"
#include "ui/windows/ImageWindow.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QMouseEvent>
#include <QPainter>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ct {

// ============================================================================
// CalibrationDialog (Dark / Flat / Defect BPM / Multi-Frame Avg / Live Soft Calib)
// ============================================================================

CalibrationDialog::CalibrationDialog(ActiveWindowGetter activeWindowGetter,
                                     OpenWindowsGetter openWindowsGetter,
                                     CreateResultWindowCallback createWindowCb,
                                     QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)),
      openWindowsGetter_(std::move(openWindowsGetter)),
      createWindowCb_(std::move(createWindowCb)) {
    setObjectName(QStringLiteral("CalibrationDialog"));
    setWindowTitle(ct::i18n::tr("Calibration & Frame Averaging"));
    setMinimumSize(340, 320);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("Image Calibration & Frame Averaging"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(ct::i18n::tr("No active image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);

    tabs_ = new QTabWidget(this);

    // ------------------------------------------------------------------------
    // Tab 0: Dark / Flat Reference & Apply
    // ------------------------------------------------------------------------
    auto *dfTab = new QWidget(tabs_);
    auto *dfLay = new QVBoxLayout(dfTab);
    ui::bindStandardLayout(dfLay);

    auto *synthRow = new QHBoxLayout;
    refSynthModeCombo_ = new QComboBox(dfTab);
    refSynthModeCombo_->setMinimumWidth(168);
    refSynthModeCombo_->addItem(ct::i18n::tr("Arithmetic Mean"), static_cast<int>(proc::FrameAverageMode::Mean));
    refSynthModeCombo_->addItem(ct::i18n::tr("Pixel-wise Median"), static_cast<int>(proc::FrameAverageMode::Median));
    refSynthModeCombo_->addItem(ct::i18n::tr("Trimmed Mean"), static_cast<int>(proc::FrameAverageMode::TrimmedMean));
    refSynthModeCombo_->setCurrentIndex(AppSettings::instance().frameAverageMode());
    targetMeanSpin_ = new QDoubleSpinBox(dfTab);
    targetMeanSpin_->setRange(0.0, 65535.0);
    targetMeanSpin_->setDecimals(1);
    targetMeanSpin_->setValue(0.0);
    targetMeanSpin_->setMinimumWidth(116);
    targetMeanSpin_->setSpecialValueText(ct::i18n::tr("Auto (Median)"));
    targetMeanSpin_->setToolTip(ct::i18n::tr("Target flat-field mean; set to 0 to preserve flat-field median"));
    synthRow->addWidget(new QLabel(ct::i18n::tr("Synthesis Mode:"), dfTab));
    synthRow->addWidget(refSynthModeCombo_, 1);
    synthRow->addWidget(new QLabel(ct::i18n::tr("Flat Target:"), dfTab));
    synthRow->addWidget(targetMeanSpin_);
    dfLay->addLayout(synthRow);

    // Dark Card
    auto *darkCard = new QFrame(dfTab);
    darkCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *dcLay = new QVBoxLayout(darkCard);
    dcLay->setContentsMargins(10, 8, 10, 8);
    dcLay->setSpacing(8);
    darkInfoLabel_ = new QLabel(ct::i18n::tr("Dark reference: Not loaded"), darkCard);
    darkInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    dcLay->addWidget(darkInfoLabel_);
    auto *dBtnRow = new QHBoxLayout;
    auto *dFilesBtn = new QPushButton(ct::i18n::tr("Synthesize Dark from Files..."), darkCard);
    dFilesBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *dWinBtn = new QPushButton(ct::i18n::tr("Use Active Image"), darkCard);
    dWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *dSaveBtn = new QPushButton(ct::i18n::tr("Export Dark..."), darkCard);
    dSaveBtn->setProperty("variant", QStringLiteral("secondary"));
    dBtnRow->addWidget(dFilesBtn, 1);
    dBtnRow->addWidget(dWinBtn);
    dBtnRow->addWidget(dSaveBtn);
    dcLay->addLayout(dBtnRow);
    dfLay->addWidget(darkCard);

    // Flat Card
    auto *flatCard = new QFrame(dfTab);
    flatCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *fcLay = new QVBoxLayout(flatCard);
    fcLay->setContentsMargins(10, 8, 10, 8);
    fcLay->setSpacing(8);
    flatInfoLabel_ = new QLabel(ct::i18n::tr("Flat reference: Not loaded"), flatCard);
    flatInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    fcLay->addWidget(flatInfoLabel_);
    auto *fBtnRow = new QHBoxLayout;
    auto *fFilesBtn = new QPushButton(ct::i18n::tr("Synthesize Flat from Files..."), flatCard);
    fFilesBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *fWinBtn = new QPushButton(ct::i18n::tr("Use Active Image"), flatCard);
    fWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *fSaveBtn = new QPushButton(ct::i18n::tr("Export Flat..."), flatCard);
    fSaveBtn->setProperty("variant", QStringLiteral("secondary"));
    fBtnRow->addWidget(fFilesBtn, 1);
    fBtnRow->addWidget(fWinBtn);
    fBtnRow->addWidget(fSaveBtn);
    fcLay->addLayout(fBtnRow);
    dfLay->addWidget(flatCard);

    auto *applyDfRow = new QHBoxLayout;
    auto *applyDarkBtn = new QPushButton(ct::i18n::tr("Dark Correction Only"), dfTab);
    applyDarkBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *applyFlatBtn = new QPushButton(ct::i18n::tr("Flat Correction (with Dark)"), dfTab);
    applyFlatBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *applyAllBtn = new QPushButton(ct::i18n::tr("Full Calibration (Dark+Flat+BPM)"), dfTab);
    applyAllBtn->setToolTip(ct::i18n::tr("Run dark correction, flat-field correction, and bad-pixel repair sequentially"));
    applyAllBtn->setProperty("variant", QStringLiteral("primary"));
    applyDfRow->addWidget(applyDarkBtn);
    applyDfRow->addWidget(applyFlatBtn);
    applyDfRow->addWidget(applyAllBtn, 1);
    dfLay->addLayout(applyDfRow);
    dfLay->addStretch(1);
    tabs_->addTab(dfTab, ct::i18n::tr("Dark / Flat Calibration"));

    // ------------------------------------------------------------------------
    // Tab 1: Bad-Pixel Map (BPM) Detection & Repair
    // ------------------------------------------------------------------------
    auto *bpmTab = new QWidget(tabs_);
    auto *bpmLay = new QVBoxLayout(bpmTab);
    ui::bindStandardLayout(bpmLay);

    auto *bpmCard = new QFrame(bpmTab);
    bpmCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *bf = new QFormLayout(bpmCard);
    ui::bindStandardLayout(bf, false);

    defectInfoLabel_ = new QLabel(ct::i18n::tr("Bad-Pixel Map (BPM): Not loaded"), bpmCard);
    defectInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    bf->addRow(defectInfoLabel_);

    auto *chkRow = new QHBoxLayout;
    detDeadCheck_ = new QCheckBox(ct::i18n::tr("Dead / Low-response"), bpmCard);
    detDeadCheck_->setChecked(true);
    detHotCheck_ = new QCheckBox(ct::i18n::tr("Hot / Saturated"), bpmCard);
    detHotCheck_->setChecked(true);
    detLocalCheck_ = new QCheckBox(ct::i18n::tr("Local σ Outlier"), bpmCard);
    detLocalCheck_->setChecked(true);
    detLinesCheck_ = new QCheckBox(ct::i18n::tr("Bad Rows / Columns"), bpmCard);
    detLinesCheck_->setChecked(true);
    chkRow->addWidget(detDeadCheck_);
    chkRow->addWidget(detHotCheck_);
    chkRow->addWidget(detLocalCheck_);
    chkRow->addWidget(detLinesCheck_);
    bf->addRow(ct::i18n::tr("Detection Criteria:"), chkRow);

    detSigmaSpin_ = new QDoubleSpinBox(bpmCard);
    detSigmaSpin_->setRange(2.5, 20.0);
    detSigmaSpin_->setSingleStep(0.5);
    detSigmaSpin_->setDecimals(1);
    detSigmaSpin_->setValue(6.0);
    detSigmaSpin_->setSuffix(QStringLiteral(" σ"));
    bf->addRow(ct::i18n::tr("Outlier Threshold:"), detSigmaSpin_);

    repairModeCombo_ = new QComboBox(bpmCard);
    repairModeCombo_->addItem(ct::i18n::tr("Line-aware directional interpolation + neighbor median (Recommended)"),
                              static_cast<int>(proc::DefectRepairMode::DirectionalLineAware));
    repairModeCombo_->addItem(ct::i18n::tr("3×3 Valid Neighbor Median"),
                              static_cast<int>(proc::DefectRepairMode::NeighborMedian3x3));
    repairModeCombo_->addItem(ct::i18n::tr("5×5 Valid Neighbor Median"),
                              static_cast<int>(proc::DefectRepairMode::NeighborMedian5x5));
    bf->addRow(ct::i18n::tr("Repair Interpolation:"), repairModeCombo_);

    previewOverlayCheck_ = new QCheckBox(ct::i18n::tr("Highlight bad pixels in red on active canvas (non-destructive)"), bpmCard);
    bf->addRow(previewOverlayCheck_);
    bpmLay->addWidget(bpmCard);

    auto *bpmBtnRow1 = new QHBoxLayout;
    auto *detectBtn = new QPushButton(ct::i18n::tr("Auto-Detect Bad-Pixel Map"), bpmTab);
    detectBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *loadBpmBtn = new QPushButton(ct::i18n::tr("Import BPM Mask..."), bpmTab);
    loadBpmBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *saveBpmBtn = new QPushButton(ct::i18n::tr("Export BPM Mask..."), bpmTab);
    saveBpmBtn->setProperty("variant", QStringLiteral("secondary"));
    bpmBtnRow1->addWidget(detectBtn, 1);
    bpmBtnRow1->addWidget(loadBpmBtn);
    bpmBtnRow1->addWidget(saveBpmBtn);
    bpmLay->addLayout(bpmBtnRow1);

    auto *applyBpmBtn = new QPushButton(ct::i18n::tr("Repair Bad Pixels on Active Image (Undoable)"), bpmTab);
    applyBpmBtn->setProperty("variant", QStringLiteral("primary"));
    bpmLay->addWidget(applyBpmBtn);
    bpmLay->addStretch(1);
    tabs_->addTab(bpmTab, ct::i18n::tr("Bad-Pixel Map and Repair"));

    // ------------------------------------------------------------------------
    // Tab 2: Multi-Frame Average (Offline + Live Sliding Average & Live Soft Calib)
    // ------------------------------------------------------------------------
    auto *avgTab = new QWidget(tabs_);
    auto *avgLay = new QVBoxLayout(avgTab);
    ui::bindStandardLayout(avgLay);

    auto *offCard = new QFrame(avgTab);
    offCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *of = new QFormLayout(offCard);
    ui::bindStandardLayout(of, false);
    avgModeCombo_ = new QComboBox(offCard);
    avgModeCombo_->addItem(ct::i18n::tr("Arithmetic Mean"), static_cast<int>(proc::FrameAverageMode::Mean));
    avgModeCombo_->addItem(ct::i18n::tr("Pixel-wise Median"), static_cast<int>(proc::FrameAverageMode::Median));
    avgModeCombo_->addItem(ct::i18n::tr("Trimmed Mean (Reject Outliers)"), static_cast<int>(proc::FrameAverageMode::TrimmedMean));
    avgModeCombo_->setCurrentIndex(AppSettings::instance().frameAverageMode());
    of->addRow(ct::i18n::tr("Offline Frame Merge Mode:"), avgModeCombo_);

    avgOpenNewWinCheck_ = new QCheckBox(ct::i18n::tr("Open frame-averaged result in a new image window"), offCard);
    avgOpenNewWinCheck_->setChecked(true);
    of->addRow(avgOpenNewWinCheck_);

    auto *offBtnRow = new QHBoxLayout;
    auto *avgFilesBtn = new QPushButton(ct::i18n::tr("Select Disk Files to Average..."), offCard);
    avgFilesBtn->setProperty("variant", QStringLiteral("primary"));
    auto *avgWinsBtn = new QPushButton(ct::i18n::tr("Merge Open Same-Size Windows"), offCard);
    avgWinsBtn->setProperty("variant", QStringLiteral("secondary"));
    offBtnRow->addWidget(avgFilesBtn, 1);
    offBtnRow->addWidget(avgWinsBtn, 1);
    of->addRow(offBtnRow);
    avgLay->addWidget(offCard);

    auto *liveCard = new QFrame(avgTab);
    liveCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *lf = new QFormLayout(liveCard);
    ui::bindStandardLayout(lf, false);
    auto *liveNote = new QLabel(
        ct::i18n::tr("Live preview software calibration & sliding frame average (preview only; never alters raw RunStore frames)"),
        liveCard);
    liveNote->setObjectName(QStringLiteral("PanelNote"));
    liveNote->setWordWrap(true);
    lf->addRow(liveNote);

    auto *liveChkRow = new QHBoxLayout;
    liveDarkCheck_ = new QCheckBox(ct::i18n::tr("Live Dark"), liveCard);
    liveFlatCheck_ = new QCheckBox(ct::i18n::tr("Live Flat"), liveCard);
    liveDefectCheck_ = new QCheckBox(ct::i18n::tr("Live BPM"), liveCard);
    liveChkRow->addWidget(liveDarkCheck_);
    liveChkRow->addWidget(liveFlatCheck_);
    liveChkRow->addWidget(liveDefectCheck_);
    lf->addRow(ct::i18n::tr("Preview Calibration:"), liveChkRow);

    auto *slideRow = new QHBoxLayout;
    liveSlideAvgCheck_ = new QCheckBox(ct::i18n::tr("Enable live sliding frame averaging"), liveCard);
    liveSlideWinSpin_ = new QSpinBox(liveCard);
    liveSlideWinSpin_->setRange(2, 64);
    liveSlideWinSpin_->setValue(4);
    liveSlideWinSpin_->setSuffix(ct::i18n::tr(" frames"));
    auto *resetSlideBtn = new QPushButton(ct::i18n::tr("Reset Buffer"), liveCard);
    resetSlideBtn->setProperty("variant", QStringLiteral("secondary"));
    slideRow->addWidget(liveSlideAvgCheck_);
    slideRow->addWidget(liveSlideWinSpin_);
    slideRow->addWidget(resetSlideBtn);
    lf->addRow(ct::i18n::tr("Sliding Frame Average:"), slideRow);
    avgLay->addWidget(liveCard);
    avgLay->addStretch(1);
    tabs_->addTab(avgTab, ct::i18n::tr("Frame Averaging and Live Preview"));

    root->addWidget(tabs_, 1);

    statusLabel_ = new QLabel(ct::i18n::tr("Ready"), this);
    statusLabel_->setObjectName(QStringLiteral("PanelNote"));
    statusLabel_->setWordWrap(true);
    root->addWidget(statusLabel_);

    // Connections
    connect(dFilesBtn, &QPushButton::clicked, this, [this]() { loadOrBuildDark(false); });
    connect(dWinBtn, &QPushButton::clicked, this, [this]() { loadOrBuildDark(true); });
    connect(dSaveBtn, &QPushButton::clicked, this, [this]() { exportMasterMap(false); });
    connect(fFilesBtn, &QPushButton::clicked, this, [this]() { loadOrBuildFlat(false); });
    connect(fWinBtn, &QPushButton::clicked, this, [this]() { loadOrBuildFlat(true); });
    connect(fSaveBtn, &QPushButton::clicked, this, [this]() { exportMasterMap(true); });
    connect(applyDarkBtn, &QPushButton::clicked, this, [this]() { runOfflineCalibration(true, false, false); });
    connect(applyFlatBtn, &QPushButton::clicked, this, [this]() { runOfflineCalibration(true, true, false); });
    connect(applyAllBtn, &QPushButton::clicked, this, [this]() { runOfflineCalibration(true, true, true); });

    connect(detectBtn, &QPushButton::clicked, this, &CalibrationDialog::runDefectAutoDetect);
    connect(loadBpmBtn, &QPushButton::clicked, this, [this]() {
        const QString path = QFileDialog::getOpenFileName(
            this, ct::i18n::tr("Import Bad-Pixel Mask"), AppSettings::instance().lastImageDirectory(),
            io::openImageDialogFilter());
        if (path.isEmpty()) return;
        const QString fileName = QFileInfo(path).fileName();
        // Acquire a defect-only serial immediately so older auto-detects are superseded
        // without incrementing epoch_ or canceling queued dark/flat reference updates.
        const auto request = proc::CalibrationWorkspace::instance().beginDefectUpdate();
        statusLabel_->setText(ct::i18n::tr("Importing bad-pixel map in background: %1...").arg(fileName));

        QPointer<CalibrationDialog> guard(this);
        auto taskIdBox = std::make_shared<quint64>(0);
        imaging::JobSubmission sub;
        sub.lane = imaging::JobLane::BackgroundBatch;
        sub.documentId = QStringLiteral("dialog.calibration");
        sub.documentInstanceId = calibInstanceId_;
        sub.coalesceKey = QStringLiteral("calib.defect");
        sub.receiver = this;
        sub.work = [path, fileName, request](
                       const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            cv::Mat mask;
            QString err;
            if (!proc::loadDefectMaskFile(path, &mask, &err)) {
                out.ok = false;
                out.errorMessage = err;
                return;
            }
            if (!proc::CalibrationWorkspace::instance().commitDefectUpdate(
                    request, mask, fileName, ctx.toFilterContext())) {
                out.ok = false;
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            out.ok = true;
        };
        sub.onCompleted = [guard, taskIdBox, fileName, finishCb = onTaskFinish](
                              const imaging::JobOutcome &out) {
            if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
            if (!guard) return;
            guard->activeCalibTaskIds_.removeAll(*taskIdBox);
            if (out.canceled) {
                if (guard->activeCalibTaskIds_.isEmpty()) {
                    guard->statusLabel_->setText(ct::i18n::tr("Bad-pixel import canceled or workspace changed"));
                }
                return;
            }
            if (!out.ok) {
                guard->statusLabel_->setText(
                    out.errorMessage.isEmpty() ? ct::i18n::tr("Failed to import bad-pixel mask") : out.errorMessage);
                return;
            }
            guard->refreshMapSummary();
            guard->updateDefectOverlayOnCanvas();
            guard->statusLabel_->setText(ct::i18n::tr("Imported bad-pixel map: %1").arg(fileName));
            if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
        };
        const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
        if (handle.valid()) {
            *taskIdBox = onTaskBegin
                             ? onTaskBegin(ct::i18n::tr("Import Bad-Pixel Map"), -1, [handle]() {
                                   imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                               })
                             : 0;
            if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
        } else {
            statusLabel_->setText(ct::i18n::tr("Unable to start background bad-pixel import task"));
        }
    });
    connect(saveBpmBtn, &QPushButton::clicked, this, [this]() {
        const auto maps = proc::CalibrationWorkspace::instance().maps();
        if (!maps.hasDefectMap()) {
            statusLabel_->setText(ct::i18n::tr("No bad-pixel map available to export"));
            return;
        }
        const QString path = QFileDialog::getSaveFileName(
            this, ct::i18n::tr("Export Bad-Pixel Mask PNG"), QStringLiteral("defect_map.png"),
            QStringLiteral("PNG (*.png)"));
        if (path.isEmpty()) return;
        QString err;
        if (proc::saveDefectMaskFile(maps.defectMask8U, path, &err)) {
            statusLabel_->setText(ct::i18n::tr("Exported bad-pixel mask to %1").arg(path));
        } else {
            statusLabel_->setText(err);
        }
    });
    connect(previewOverlayCheck_, &QCheckBox::toggled, this, [this](bool) {
        updateDefectOverlayOnCanvas();
    });
    connect(applyBpmBtn, &QPushButton::clicked, this, [this]() { runOfflineCalibration(false, false, true); });

    connect(avgFilesBtn, &QPushButton::clicked, this, [this]() { runOfflineFrameAverage(false); });
    connect(avgWinsBtn, &QPushButton::clicked, this, [this]() { runOfflineFrameAverage(true); });

    for (auto *chk : {liveDarkCheck_, liveFlatCheck_, liveDefectCheck_, liveSlideAvgCheck_}) {
        connect(chk, &QCheckBox::toggled, this, [this](bool) { pushLiveOptionsToActiveWindow(); });
    }
    connect(liveSlideWinSpin_, &QSpinBox::valueChanged, this, [this](int) { pushLiveOptionsToActiveWindow(); });
    connect(resetSlideBtn, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->resetLiveSlidingAverage();
            statusLabel_->setText(ct::i18n::tr("Cleared live sliding frame average buffer for active window"));
        }
    });

    calibInstanceId_ = imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
    refreshMapSummary();
}

CalibrationDialog::~CalibrationDialog() {
    for (const quint64 taskId : activeCalibTaskIds_) {
        if (taskId != 0 && onTaskFinish) {
            onTaskFinish(taskId);
        }
    }
    activeCalibTaskIds_.clear();
    imaging::ImageProcessingRuntime::instance().unregisterDocument(calibInstanceId_);
    clearOverlayWindow();
}

void CalibrationDialog::hideEvent(QHideEvent *event) {
    QWidget::hideEvent(event);
    clearOverlayWindow();
}

void CalibrationDialog::clearOverlayWindow() {
    if (overlayWindow_ && overlayWindow_->canvas()) {
        overlayWindow_->canvas()->setDefectOverlayMask({}, false);
    }
    overlayWindow_.clear();
    if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
        if (win->canvas()) win->canvas()->setDefectOverlayMask({}, false);
    }
}

void CalibrationDialog::selectTab(int index) {
    if (tabs_ && index >= 0 && index < tabs_->count()) tabs_->setCurrentIndex(index);
}

void CalibrationDialog::syncActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image"));
    } else {
        targetWindowLabel_->setText(win->displayTitle());
        const auto lcal = win->liveCalibrationOptions();
        const QSignalBlocker b1(liveDarkCheck_);
        const QSignalBlocker b2(liveFlatCheck_);
        const QSignalBlocker b3(liveDefectCheck_);
        const QSignalBlocker b4(liveSlideAvgCheck_);
        const QSignalBlocker b5(liveSlideWinSpin_);
        liveDarkCheck_->setChecked(lcal.enableDark);
        liveFlatCheck_->setChecked(lcal.enableFlat);
        liveDefectCheck_->setChecked(lcal.enableDefect);
        liveSlideAvgCheck_->setChecked(win->isLiveSlidingAverageEnabled());
        liveSlideWinSpin_->setValue(win->liveSlidingAverageWindow());
    }
    refreshMapSummary();
    updateDefectOverlayOnCanvas();
}

void CalibrationDialog::refreshMapSummary() {
    const auto maps = proc::CalibrationWorkspace::instance().maps();
    if (maps.hasDark()) {
        darkInfoLabel_->setText(
            ct::i18n::tr("Dark Ref: %1×%2 · %3 frames · Mean %4 (%5)")
                .arg(maps.darkMap32F.cols).arg(maps.darkMap32F.rows)
                .arg(maps.darkFrameCount)
                .arg(cv::mean(maps.darkMap32F)[0], 0, 'f', 1)
                .arg(maps.darkSourceLabel));
    } else {
        darkInfoLabel_->setText(ct::i18n::tr("Dark reference: Not loaded"));
    }
    if (maps.hasFlat()) {
        flatInfoLabel_->setText(
            ct::i18n::tr("Flat Ref: %1×%2 · %3 frames · Target %4 (%5)")
                .arg(maps.flatMap32F.cols).arg(maps.flatMap32F.rows)
                .arg(maps.flatFrameCount)
                .arg(maps.targetFlatMean, 0, 'f', 1)
                .arg(maps.flatSourceLabel));
    } else {
        flatInfoLabel_->setText(ct::i18n::tr("Flat reference: Not loaded"));
    }
    if (maps.hasDefectMap()) {
        defectInfoLabel_->setText(
            ct::i18n::tr("BPM: %1×%2 · %3 px · %4 bad rows · %5 bad cols (%6)")
                .arg(maps.defectMask8U.cols).arg(maps.defectMask8U.rows)
                .arg(maps.defectPixelCount)
                .arg(maps.badRowCount)
                .arg(maps.badColCount)
                .arg(maps.defectSourceLabel));
    } else {
        defectInfoLabel_->setText(ct::i18n::tr("Bad-Pixel Map (BPM): Not loaded"));
    }
}

void CalibrationDialog::loadOrBuildDark(bool fromActiveWindow) {
    std::vector<imaging::ImageBuffer> memFrames;
    QStringList filePaths;
    QString label;
    if (fromActiveWindow) {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->hasImage() || !win->document()) {
            statusLabel_->setText(ct::i18n::tr("Please open a dark-field image window first"));
            return;
        }
        memFrames.push_back(win->document()->rawBuffer());
        label = win->displayTitle();
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, ct::i18n::tr("Select one or more dark-field images (auto-synthesized into master dark)"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.isEmpty()) return;
        label = filePaths.size() == 1 ? QFileInfo(filePaths.first()).fileName()
                                      : ct::i18n::tr("%1-frame synthesis").arg(filePaths.size());
    }
    const auto mode = static_cast<proc::FrameAverageMode>(refSynthModeCombo_->currentData().toInt());
    const double targetMean = targetMeanSpin_->value();
    const auto request = proc::CalibrationWorkspace::instance().beginReferenceUpdate(
        proc::CalibrationReferenceKind::Dark);
    statusLabel_->setText(ct::i18n::tr("Synthesizing master dark reference in background..."));

    QPointer<CalibrationDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::BackgroundBatch;
    sub.documentId = QStringLiteral("dialog.calibration");
    sub.documentInstanceId = calibInstanceId_;
    sub.coalesceKey = QStringLiteral("calib.dark");
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) {
            guard->onTaskUpdate(*taskIdBox, pct, QString());
        }
    };
    sub.work = [memFrames = std::move(memFrames), filePaths, label, mode, targetMean, request](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        std::vector<cv::Mat> frames;
        for (const auto &buf : memFrames) {
            if (!buf.isNull()) frames.push_back(buf.readOnlyMatView().clone());
        }
        for (int i = 0; i < filePaths.size(); ++i) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            io::LoadedCtImage loaded;
            if (io::loadCtImageFile(filePaths[i], &loaded) && !loaded.image.isNull()) {
                frames.push_back(proc::qImageToCvMatCopy(loaded.image));
            }
            ctx.reportProgress(((i + 1) * 70) / std::max<int>(1, filePaths.size()));
        }
        cv::Mat dark32;
        QString err;
        if (!proc::buildMasterReference32F(frames, mode, &dark32, &err)) {
            out.ok = false;
            out.errorMessage = err;
            return;
        }
        const proc::CalibrationReference reference{
            std::move(dark32), frames.front().depth(), static_cast<int>(frames.size()),
            filePaths.size() > 1 ? ct::i18n::tr("%1-frame synthesis").arg(frames.size()) : label};
        out.ok = proc::CalibrationWorkspace::instance().commitReferenceUpdate(
            request, reference, targetMean, ctx.toFilterContext());
        out.canceled = !out.ok;
        ctx.reportProgress(100);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        guard->activeCalibTaskIds_.removeAll(*taskIdBox);
        if (out.canceled) {
            if (guard->activeCalibTaskIds_.isEmpty()) guard->statusLabel_->setText(ct::i18n::tr("Reference synthesis canceled or workspace changed"));
            return;
        }
        if (!out.ok) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("Master dark synthesis failed") : out.errorMessage);
            return;
        }
        guard->refreshMapSummary();
        guard->statusLabel_->setText(ct::i18n::tr("Master dark reference updated"));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(ct::i18n::tr("Synthesize Master Dark"), 5, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    } else {
        statusLabel_->setText(ct::i18n::tr("Unable to start background master dark synthesis task"));
    }
}

void CalibrationDialog::loadOrBuildFlat(bool fromActiveWindow) {
    std::vector<imaging::ImageBuffer> memFrames;
    QStringList filePaths;
    QString label;
    if (fromActiveWindow) {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->hasImage() || !win->document()) {
            statusLabel_->setText(ct::i18n::tr("Please open a flat-field / air reference image window first"));
            return;
        }
        memFrames.push_back(win->document()->rawBuffer());
        label = win->displayTitle();
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, ct::i18n::tr("Select one or more flat-field images (auto-synthesized into master flat)"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.isEmpty()) return;
        label = filePaths.size() == 1 ? QFileInfo(filePaths.first()).fileName()
                                      : ct::i18n::tr("%1-frame synthesis").arg(filePaths.size());
    }
    const auto mode = static_cast<proc::FrameAverageMode>(refSynthModeCombo_->currentData().toInt());
    const double targetMean = targetMeanSpin_->value();
    const auto request = proc::CalibrationWorkspace::instance().beginReferenceUpdate(
        proc::CalibrationReferenceKind::Flat);
    statusLabel_->setText(ct::i18n::tr("Synthesizing master flat reference in background..."));

    QPointer<CalibrationDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::BackgroundBatch;
    sub.documentId = QStringLiteral("dialog.calibration");
    sub.documentInstanceId = calibInstanceId_;
    sub.coalesceKey = QStringLiteral("calib.flat");
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) {
            guard->onTaskUpdate(*taskIdBox, pct, QString());
        }
    };
    sub.work = [memFrames = std::move(memFrames), filePaths, label, mode, targetMean, request](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        std::vector<cv::Mat> frames;
        for (const auto &buf : memFrames) {
            if (!buf.isNull()) frames.push_back(buf.readOnlyMatView().clone());
        }
        for (int i = 0; i < filePaths.size(); ++i) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            io::LoadedCtImage loaded;
            if (io::loadCtImageFile(filePaths[i], &loaded) && !loaded.image.isNull()) {
                frames.push_back(proc::qImageToCvMatCopy(loaded.image));
            }
            ctx.reportProgress(((i + 1) * 70) / std::max<int>(1, filePaths.size()));
        }
        cv::Mat flat32;
        QString err;
        if (!proc::buildMasterReference32F(frames, mode, &flat32, &err)) {
            out.ok = false;
            out.errorMessage = err;
            return;
        }
        const proc::CalibrationReference reference{
            std::move(flat32), frames.front().depth(), static_cast<int>(frames.size()),
            filePaths.size() > 1 ? ct::i18n::tr("%1-frame synthesis").arg(frames.size()) : label};
        out.ok = proc::CalibrationWorkspace::instance().commitReferenceUpdate(
            request, reference, targetMean, ctx.toFilterContext());
        out.canceled = !out.ok;
        ctx.reportProgress(100);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        guard->activeCalibTaskIds_.removeAll(*taskIdBox);
        if (out.canceled) {
            if (guard->activeCalibTaskIds_.isEmpty()) guard->statusLabel_->setText(ct::i18n::tr("Reference synthesis canceled or workspace changed"));
            return;
        }
        if (!out.ok) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("Master flat synthesis failed") : out.errorMessage);
            return;
        }
        guard->refreshMapSummary();
        guard->statusLabel_->setText(ct::i18n::tr("Master flat reference and gain map updated"));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(ct::i18n::tr("Synthesize Master Flat"), 5, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    } else {
        statusLabel_->setText(ct::i18n::tr("Unable to start background master flat synthesis task"));
    }
}

void CalibrationDialog::exportMasterMap(bool isFlat) {
    const auto maps = proc::CalibrationWorkspace::instance().maps();
    const cv::Mat &src32 = isFlat ? maps.flatMap32F : maps.darkMap32F;
    if (src32.empty()) {
        statusLabel_->setText(isFlat ? ct::i18n::tr("No master flat reference available to export") : ct::i18n::tr("No master dark reference available to export"));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, isFlat ? ct::i18n::tr("Export Master Flat Reference") : ct::i18n::tr("Export Master Dark Reference"),
        isFlat ? QStringLiteral("master_flat.tif") : QStringLiteral("master_dark.tif"),
        ct::i18n::tr("Lossless TIFF (*.tif *.tiff)"));
    if (path.isEmpty()) return;
    cv::Mat outMat;
    src32.convertTo(outMat, maps.sourceDepth);
    io::SaveLosslessTiffOptions sopts;
    sopts.validBits = (maps.sourceDepth == CV_16U) ? 16 : 8;
    QString err;
    if (io::saveLosslessTiffFile(path, proc::cvMatToQImageCopy(outMat), sopts, &err)) {
        statusLabel_->setText(ct::i18n::tr("Exported to %1").arg(path));
    } else {
        statusLabel_->setText(err);
    }
}

void CalibrationDialog::runDefectAutoDetect() {
    const auto initialSnapshot = proc::CalibrationWorkspace::instance().snapshot();
    const bool hasCurrentRef =
        initialSnapshot.maps && (initialSnapshot.maps->hasDark() || initialSnapshot.maps->hasFlat());
    imaging::ImageBuffer singleBuf;
    if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
        if (win->hasImage() && win->document()) singleBuf = win->document()->rawBuffer();
    }
    if (!hasCurrentRef && singleBuf.isNull() && activeCalibTaskIds_.isEmpty()) {
        statusLabel_->setText(ct::i18n::tr("Load dark/flat references or open an active image before running bad-pixel detection"));
        return;
    }
    proc::DefectDetectOptions opts;
    opts.detectDeadPixels = detDeadCheck_->isChecked();
    opts.detectHotPixels = detHotCheck_->isChecked();
    opts.detectLocalOutliers = detLocalCheck_->isChecked();
    opts.detectBadLines = detLinesCheck_->isChecked();
    opts.hotDarkSigma = detSigmaSpin_->value();
    opts.localResidualSigma = detSigmaSpin_->value();
    const double sigmaVal = detSigmaSpin_->value();
    const auto request = proc::CalibrationWorkspace::instance().beginDefectUpdate();
    statusLabel_->setText(ct::i18n::tr("Detecting bad pixels and lines in background..."));

    struct DefectDetectPayload {
        int defectCount = 0;
        int badRows = 0;
        int badCols = 0;
    };
    QPointer<CalibrationDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::BackgroundBatch;
    sub.documentId = QStringLiteral("dialog.calibration");
    sub.documentInstanceId = calibInstanceId_;
    sub.coalesceKey = QStringLiteral("calib.defect");
    sub.receiver = this;
    sub.work = [singleBuf = std::move(singleBuf), opts, sigmaVal, request](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            return;
        }
        // Snapshot the latest immutable references when execution begins so any
        // dark/flat update queued earlier is already visible, and commit only
        // the BPM fields without replacing the workspace or bumping epoch_.
        const auto snap = proc::CalibrationWorkspace::instance().snapshot();
        const cv::Mat dark32 = snap.maps ? snap.maps->darkMap32F : cv::Mat();
        const cv::Mat flat32 = snap.maps ? snap.maps->flatMap32F : cv::Mat();
        cv::Mat singleMat = singleBuf.isNull() ? cv::Mat() : singleBuf.readOnlyMatView();
        if (dark32.empty() && flat32.empty() && singleMat.empty()) {
            out.ok = false;
            out.errorMessage = ct::i18n::tr("Load dark/flat references or open an active image before running bad-pixel detection");
            return;
        }
        int badRows = 0, badCols = 0;
        cv::Mat mask = proc::detectDefectMap(dark32, flat32, singleMat, opts, &badRows, &badCols);
        if (mask.empty()) {
            out.ok = false;
            out.errorMessage = ct::i18n::tr("Bad-pixel detection failed");
            return;
        }
        const QString label = ct::i18n::tr("Auto-detected (%1σ)").arg(sigmaVal, 0, 'f', 1);
        if (!proc::CalibrationWorkspace::instance().commitDefectUpdate(
                request, mask, label, ctx.toFilterContext())) {
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            return;
        }
        auto payload = std::make_shared<DefectDetectPayload>();
        payload->defectCount = cv::countNonZero(mask);
        payload->badRows = badRows;
        payload->badCols = badCols;
        out.ok = true;
        out.payload = std::move(payload);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        guard->activeCalibTaskIds_.removeAll(*taskIdBox);
        if (out.canceled) {
            if (guard->activeCalibTaskIds_.isEmpty()) {
                guard->statusLabel_->setText(ct::i18n::tr("Bad-pixel detection canceled or map already updated"));
            }
            return;
        }
        if (!out.ok || !out.payload) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("Bad-pixel detection failed") : out.errorMessage);
            return;
        }
        auto payload = std::static_pointer_cast<DefectDetectPayload>(out.payload);
        guard->refreshMapSummary();
        guard->previewOverlayCheck_->setChecked(true);
        guard->updateDefectOverlayOnCanvas();
        guard->statusLabel_->setText(
            ct::i18n::tr("Bad-pixel detection complete: %1 bad pixels, %2 bad rows, %3 bad cols")
                .arg(payload->defectCount).arg(payload->badRows).arg(payload->badCols));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(ct::i18n::tr("Auto-Detect Bad Pixels"), -1, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    }
}

void CalibrationDialog::updateDefectOverlayOnCanvas() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (overlayWindow_ && overlayWindow_.data() != win) {
        if (overlayWindow_->canvas()) {
            overlayWindow_->canvas()->setDefectOverlayMask({}, false);
        }
        overlayWindow_.clear();
    }
    if (!win || !win->canvas()) return;
    const auto maps = proc::CalibrationWorkspace::instance().maps();
    if (isVisible() && previewOverlayCheck_->isChecked() && maps.hasDefectMap() &&
        win->hasImage() &&
        maps.defectMask8U.cols == win->canvas()->imageSize().width() &&
        maps.defectMask8U.rows == win->canvas()->imageSize().height()) {
        win->canvas()->setDefectOverlayMask(proc::cvMatToQImageCopy(maps.defectMask8U), true);
        overlayWindow_ = win;
    } else {
        win->canvas()->setDefectOverlayMask({}, false);
        if (overlayWindow_.data() == win) overlayWindow_.clear();
    }
}

void CalibrationDialog::runOfflineCalibration(bool dark, bool flat, bool defect) {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->hasImage()) {
        statusLabel_->setText(ct::i18n::tr("Please open or select a target image window first"));
        return;
    }
    auto maps = proc::CalibrationWorkspace::instance().maps();
    if (flat && targetMeanSpin_->value() > 1.0 && maps.hasFlat()) {
        maps.rebuildGainMap(targetMeanSpin_->value());
    }
    const cv::Size targetSz(win->canvas()->imageSize().width(), win->canvas()->imageSize().height());
    if (dark && !flat && (!maps.hasDark() || maps.darkMap32F.size() != targetSz)) {
        statusLabel_->setText(ct::i18n::tr("Missing same-size dark reference for the active image"));
        return;
    }
    if (flat && (!maps.hasFlat() || maps.gainMap32F.size() != targetSz)) {
        statusLabel_->setText(ct::i18n::tr("Missing same-size flat reference for the active image"));
        return;
    }
    if (defect && !dark && !flat && (!maps.hasDefectMap() || maps.defectMask8U.size() != targetSz)) {
        statusLabel_->setText(ct::i18n::tr("Missing same-size bad-pixel map (run Auto-Detect or import a BPM first)"));
        return;
    }

    proc::LiveCalibrationOptions opts;
    opts.enableDark = dark && maps.hasDark() && maps.darkMap32F.size() == targetSz;
    opts.enableFlat = flat && maps.hasFlat() && maps.gainMap32F.size() == targetSz;
    opts.enableDefect = defect && maps.hasDefectMap() && maps.defectMask8U.size() == targetSz;
    opts.defectRepairMode = static_cast<proc::DefectRepairMode>(repairModeCombo_->currentData().toInt());

    QStringList names;
    if (opts.enableDark) names << ct::i18n::tr("Offset");
    if (opts.enableFlat) names << ct::i18n::tr("Flat");
    if (opts.enableDefect) names << ct::i18n::tr("Defect");
    const QString title = names.join(QStringLiteral("+")) + ct::i18n::tr("Correction");

    QPointer<CalibrationDialog> guard(this);
    (void)win->applyCustomTaskAsync(
        [maps, opts, title](const cv::Mat &in, const proc::FilterExecutionContext &ctx) {
            proc::FilterExecutionResult r;
            r.algorithmId = QStringLiteral("calib.pipeline");
            r.algorithmName = title;
            ctx.reportProgress(40);
            cv::Mat out = proc::applyCalibrationPipeline(in, maps, opts);
            ctx.reportProgress(100);
            r.outputMat = std::move(out);
            r.outputImage = proc::cvMatToQImageCopy(r.outputMat);
            r.ok = !r.outputMat.empty();
            r.summary = title + ct::i18n::tr("Complete");
            return r;
        },
        true,
        {},
        [guard](const proc::FilterExecutionResult &res) {
            if (!guard) return;
            guard->statusLabel_->setText(res.ok ? res.summary : res.errorMessage);
            if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), !res.ok);
        },
        title);
}

void CalibrationDialog::runOfflineFrameAverage(bool fromOpenWindows) {
    std::vector<imaging::ImageBuffer> memFrames;
    QStringList filePaths;
    if (fromOpenWindows) {
        if (!openWindowsGetter_) return;
        for (const auto &entry : openWindowsGetter_()) {
            if (entry.window && entry.window->hasImage() && entry.window->document()) {
                const auto buf = entry.window->document()->rawBuffer();
                if (!buf.isNull() &&
                    (memFrames.empty() ||
                     (buf.size() == memFrames.front().size() &&
                      buf.format() == memFrames.front().format()))) {
                    memFrames.push_back(buf);
                }
            }
        }
        if (memFrames.size() < 2) {
            statusLabel_->setText(ct::i18n::tr("Fewer than 2 valid same-size images available"));
            return;
        }
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, ct::i18n::tr("Select Same-Size Images for Frame Averaging"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.size() < 2) {
            statusLabel_->setText(ct::i18n::tr("Please select at least 2 images"));
            return;
        }
    }

    proc::FrameAverageOptions opts;
    opts.mode = static_cast<proc::FrameAverageMode>(avgModeCombo_->currentData().toInt());
    const bool openNewWin = avgOpenNewWinCheck_->isChecked();
    statusLabel_->setText(ct::i18n::tr("Computing multi-frame average in background..."));

    struct FrameAvgPayload {
        proc::FilterExecutionResult res;
        std::size_t frameCount = 0;
    };
    QPointer<CalibrationDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::BackgroundBatch;
    sub.documentId = QStringLiteral("dialog.calibration");
    sub.documentInstanceId = calibInstanceId_;
    sub.coalesceKey = QStringLiteral("calib.avg");
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) {
            guard->onTaskUpdate(*taskIdBox, pct, QString());
        }
    };
    sub.work = [memFrames = std::move(memFrames), filePaths, opts](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        std::vector<cv::Mat> frames;
        for (const auto &buf : memFrames) {
            if (!buf.isNull()) frames.push_back(buf.readOnlyMatView().clone());
        }
        for (int i = 0; i < filePaths.size(); ++i) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            io::LoadedCtImage loaded;
            if (io::loadCtImageFile(filePaths[i], &loaded) && !loaded.image.isNull()) {
                cv::Mat m = proc::qImageToCvMatCopy(loaded.image);
                if (frames.empty() ||
                    (m.size() == frames.front().size() && m.depth() == frames.front().depth())) {
                    frames.push_back(std::move(m));
                }
            }
            ctx.reportProgress(((i + 1) * 70) / std::max<int>(1, filePaths.size()));
        }
        if (frames.size() < 2) {
            out.ok = false;
            out.errorMessage = ct::i18n::tr("Fewer than 2 valid same-size images available");
            return;
        }
        auto payload = std::make_shared<FrameAvgPayload>();
        payload->frameCount = frames.size();
        payload->res = proc::computeMultiFrameAverage(frames, opts);
        ctx.reportProgress(100);
        out.ok = payload->res.ok;
        out.errorMessage = payload->res.errorMessage;
        out.payload = std::move(payload);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish, openNewWin](
                          const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        guard->activeCalibTaskIds_.removeAll(*taskIdBox);
        if (out.canceled) return;
        if (!out.ok || !out.payload) {
            const QString msg = out.errorMessage.isEmpty() ? ct::i18n::tr("Multi-frame averaging failed") : out.errorMessage;
            guard->statusLabel_->setText(msg);
            if (guard->onStatusFeedback) guard->onStatusFeedback(msg, true);
            return;
        }
        auto payload = std::static_pointer_cast<FrameAvgPayload>(out.payload);
        if (openNewWin && guard->createWindowCb_) {
            guard->createWindowCb_(payload->res.outputImage,
                                   ct::i18n::tr("Frame Average (%1 frames)").arg(payload->frameCount),
                                   payload->res.summary);
        } else if (auto *win = guard->activeWindowGetter_ ? guard->activeWindowGetter_() : nullptr) {
            if (win->hasImage()) {
                win->commitExternalResultUndoable(payload->res.outputImage,
                                                  ct::i18n::tr("Frame Average"),
                                                  payload->res.summary);
            } else {
                win->openInMemoryImage(payload->res.outputImage,
                                       ct::i18n::tr("Frame Average"),
                                       payload->res.summary);
            }
        }
        guard->statusLabel_->setText(payload->res.summary);
        if (guard->onStatusFeedback) guard->onStatusFeedback(payload->res.summary, false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(ct::i18n::tr("Offline Frame Average"), 5, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    }
}

void CalibrationDialog::pushLiveOptionsToActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win) return;
    proc::LiveCalibrationOptions opts;
    opts.enableDark = liveDarkCheck_->isChecked();
    opts.enableFlat = liveFlatCheck_->isChecked();
    opts.enableDefect = liveDefectCheck_->isChecked();
    opts.defectRepairMode = static_cast<proc::DefectRepairMode>(repairModeCombo_->currentData().toInt());
    win->setLiveCalibrationOptions(opts);
    win->setLiveSlidingAverage(liveSlideAvgCheck_->isChecked(), liveSlideWinSpin_->value());
    statusLabel_->setText(ct::i18n::tr("Updated live preview pipeline for active window (raw saved acquisition data unaffected)"));
}

// ============================================================================
// Interactive 2D FFT Magnitude Spectrum + Click-to-Add Symmetric Notch Widget
// ============================================================================

class FftSpectrumWidget final : public QWidget {
public:
    explicit FftSpectrumWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setMinimumSize(280, 280);
        setCursor(Qt::CrossCursor);
        connect(&theme::Events::instance(), &theme::Events::changed, this, [this]() { update(); });
    }

    void setSpectrumImage(const QImage &img) {
        spectrum_ = img;
        update();
    }
    void setFilterPreview(proc::FftFilterType type, double d0Norm, double d1Norm, double notchRadiusNorm) {
        type_ = type;
        d0Norm_ = d0Norm;
        d1Norm_ = d1Norm;
        notchRadiusNorm_ = notchRadiusNorm;
        update();
    }
    const std::vector<proc::FftNotchPoint> &notches() const noexcept { return notches_; }
    void clearNotches() {
        notches_.clear();
        update();
        if (onNotchesChanged) onNotchesChanged();
    }

    std::function<void()> onNotchesChanged;

protected:
    QRectF displayRect() const {
        const qreal side = std::max<qreal>(32.0, std::min(width(), height()) - 12.0);
        return QRectF((width() - side) * 0.5, (height() - side) * 0.5, side, side);
    }

    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.setRenderHint(QPainter::Antialiasing, true);
        const auto &tok = theme::tokens();
        const auto &pal = theme::visualPalette();
        p.fillRect(rect(), pal.canvas);
        const QRectF r = displayRect();
        p.setPen(QPen(tok.border, 1.0));
        p.drawRect(r.adjusted(-0.5, -0.5, 0.5, 0.5));

        if (spectrum_.isNull()) {
            p.setPen(tok.secondaryText);
            p.drawText(r, Qt::AlignCenter, ct::i18n::tr("No active image spectrum"));
            return;
        }
        p.drawImage(r, spectrum_);

        const QPointF dc = r.center();
        // Faint DC crosshair
        p.setPen(QPen(QColor(255, 255, 255, 70), 1.0, Qt::DotLine));
        p.drawLine(QPointF(r.left(), dc.y()), QPointF(r.right(), dc.y()));
        p.drawLine(QPointF(dc.x(), r.top()), QPointF(dc.x(), r.bottom()));

        // Cutoff frequency rings
        const qreal halfDiag = std::hypot(r.width() * 0.5, r.height() * 0.5);
        p.save();
        p.setClipRect(r);
        if (type_ != proc::FftFilterType::NotchOnly) {
            const qreal r0 = d0Norm_ * halfDiag;
            p.setPen(QPen(QColor(QStringLiteral("#38BDF8")), 1.6, Qt::DashLine));
            p.setBrush(Qt::NoBrush);
            p.drawEllipse(dc, r0, r0);
            if (type_ == proc::FftFilterType::Bandpass || type_ == proc::FftFilterType::Bandstop) {
                const qreal r1 = d1Norm_ * halfDiag;
                p.setPen(QPen(QColor(QStringLiteral("#A855F7")), 1.6, Qt::DashLine));
                p.drawEllipse(dc, r1, r1);
            }
        }

        // Conjugate-symmetric notch circles
        for (const auto &n : notches_) {
            const qreal dx = n.uNorm * r.width();
            const qreal dy = n.vNorm * r.height();
            const qreal nr = std::max<qreal>(4.0, n.radiusNorm * std::min(r.width(), r.height()));
            p.setPen(QPen(QColor(QStringLiteral("#F59E0B")), 1.8));
            p.setBrush(QColor(245, 158, 11, 64));
            p.drawEllipse(QPointF(dc.x() + dx, dc.y() + dy), nr, nr);
            p.drawEllipse(QPointF(dc.x() - dx, dc.y() - dy), nr, nr);
        }
        p.restore();
    }

    void mousePressEvent(QMouseEvent *event) override {
        if (spectrum_.isNull()) return;
        const QRectF r = displayRect();
        if (!r.contains(event->position())) return;
        const QPointF dc = r.center();
        const double uNorm = (event->position().x() - dc.x()) / std::max(1.0, r.width());
        const double vNorm = (event->position().y() - dc.y()) / std::max(1.0, r.height());

        if (event->button() == Qt::LeftButton) {
            // Avoid clicking directly on DC origin
            if (std::hypot(uNorm, vNorm) < 0.015) return;
            notches_.push_back({uNorm, vNorm, notchRadiusNorm_});
            update();
            if (onNotchesChanged) onNotchesChanged();
            event->accept();
        } else if (event->button() == Qt::RightButton && !notches_.empty()) {
            // Remove nearest notch pair
            std::size_t bestIdx = 0;
            double bestDist = 1e9;
            for (std::size_t i = 0; i < notches_.size(); ++i) {
                const double d1 = std::hypot(uNorm - notches_[i].uNorm, vNorm - notches_[i].vNorm);
                const double d2 = std::hypot(uNorm + notches_[i].uNorm, vNorm + notches_[i].vNorm);
                const double d = std::min(d1, d2);
                if (d < bestDist) {
                    bestDist = d;
                    bestIdx = i;
                }
            }
            if (bestDist < 0.12) {
                notches_.erase(notches_.begin() + static_cast<std::ptrdiff_t>(bestIdx));
                update();
                if (onNotchesChanged) onNotchesChanged();
            }
            event->accept();
        }
    }

private:
    QImage spectrum_;
    proc::FftFilterType type_ = proc::FftFilterType::Lowpass;
    double d0Norm_ = 0.25;
    double d1Norm_ = 0.45;
    double notchRadiusNorm_ = 0.035;
    std::vector<proc::FftNotchPoint> notches_;
};

// ============================================================================
// FftFilterDialog
// ============================================================================

FftFilterDialog::FftFilterDialog(ActiveWindowGetter activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("FftFilterDialog"));
    setWindowTitle(ct::i18n::tr("FFT Frequency Filter"));
    setMinimumSize(360, 320);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("2D Fourier Frequency Filter"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(ct::i18n::tr("No active image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);

    auto *bodyRow = new QHBoxLayout;
    bodyRow->setSpacing(12);

    // Left: interactive 2D spectrum
    auto *specCard = new QFrame(this);
    specCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *specLay = new QVBoxLayout(specCard);
    ui::bindStandardLayout(specLay, false);
    spectrumWidget_ = new FftSpectrumWidget(specCard);
    notchSummaryLabel_ = new QLabel(
        ct::i18n::tr("Left-click to add conjugate notch pair · Right-click to remove"), specCard);
    notchSummaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    notchSummaryLabel_->setWordWrap(true);
    auto *specBtnRow = new QHBoxLayout;
    auto *refreshSpecBtn = new QPushButton(ct::i18n::tr("Refresh Spectrum"), specCard);
    refreshSpecBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *clearNotchBtn = new QPushButton(ct::i18n::tr("Clear Notches"), specCard);
    clearNotchBtn->setProperty("variant", QStringLiteral("secondary"));
    specBtnRow->addWidget(refreshSpecBtn);
    specBtnRow->addWidget(clearNotchBtn);
    specLay->addWidget(spectrumWidget_, 1);
    specLay->addWidget(notchSummaryLabel_);
    specLay->addLayout(specBtnRow);
    bodyRow->addWidget(specCard, 1);

    // Right: parameters
    auto *paramCard = new QFrame(this);
    paramCard->setObjectName(QStringLiteral("SettingsCard"));
    paramCard->setMinimumWidth(260);
    auto *pf = new QFormLayout(paramCard);
    ui::bindStandardLayout(pf, false);

    typeCombo_ = new QComboBox(paramCard);
    typeCombo_->addItem(ct::i18n::tr("Lowpass Filter"), static_cast<int>(proc::FftFilterType::Lowpass));
    typeCombo_->addItem(ct::i18n::tr("Highpass Filter"), static_cast<int>(proc::FftFilterType::Highpass));
    typeCombo_->addItem(ct::i18n::tr("Bandpass Filter"), static_cast<int>(proc::FftFilterType::Bandpass));
    typeCombo_->addItem(ct::i18n::tr("Bandstop Filter"), static_cast<int>(proc::FftFilterType::Bandstop));
    typeCombo_->addItem(ct::i18n::tr("Notch Only (Destripe)"), static_cast<int>(proc::FftFilterType::NotchOnly));
    pf->addRow(ct::i18n::tr("Filter Type:"), typeCombo_);

    profileCombo_ = new QComboBox(paramCard);
    profileCombo_->addItem(ct::i18n::tr("Butterworth"), static_cast<int>(proc::FftFilterProfile::Butterworth));
    profileCombo_->addItem(ct::i18n::tr("Gaussian"), static_cast<int>(proc::FftFilterProfile::Gaussian));
    profileCombo_->addItem(ct::i18n::tr("Ideal"), static_cast<int>(proc::FftFilterProfile::Ideal));
    pf->addRow(ct::i18n::tr("Rolloff Response:"), profileCombo_);

    d0Spin_ = new QDoubleSpinBox(paramCard);
    d0Spin_->setRange(0.01, 0.90);
    d0Spin_->setSingleStep(0.02);
    d0Spin_->setDecimals(3);
    d0Spin_->setValue(0.25);
    pf->addRow(ct::i18n::tr("Cutoff Frequency D0:"), d0Spin_);

    d1Spin_ = new QDoubleSpinBox(paramCard);
    d1Spin_->setRange(0.02, 0.98);
    d1Spin_->setSingleStep(0.02);
    d1Spin_->setDecimals(3);
    d1Spin_->setValue(0.45);
    pf->addRow(ct::i18n::tr("Upper Cutoff D1:"), d1Spin_);

    orderSpin_ = new QSpinBox(paramCard);
    orderSpin_->setRange(1, 8);
    orderSpin_->setValue(2);
    pf->addRow(ct::i18n::tr("Butterworth Order:"), orderSpin_);

    notchRadiusSpin_ = new QDoubleSpinBox(paramCard);
    notchRadiusSpin_->setRange(0.005, 0.20);
    notchRadiusSpin_->setSingleStep(0.005);
    notchRadiusSpin_->setDecimals(3);
    notchRadiusSpin_->setValue(0.035);
    pf->addRow(ct::i18n::tr("Notch Radius:"), notchRadiusSpin_);

    preserveDcCheck_ = new QCheckBox(ct::i18n::tr("Preserve DC component"), paramCard);
    preserveDcCheck_->setChecked(true);
    pf->addRow(preserveDcCheck_);

    logScaleCheck_ = new QCheckBox(ct::i18n::tr("Log magnitude spectrum"), paramCard);
    logScaleCheck_->setObjectName(QStringLiteral("FftLogScaleCheck"));
    logScaleCheck_->setChecked(AppSettings::instance().fftLogScaleDefault());
    pf->addRow(logScaleCheck_);

    applyOnRawCheck_ = new QCheckBox(ct::i18n::tr("Apply on original image"), paramCard);
    applyOnRawCheck_->setChecked(AppSettings::instance().defaultApplyOnRaw());
    pf->addRow(applyOnRawCheck_);
    bodyRow->addWidget(paramCard);
    root->addLayout(bodyRow, 1);

    resultLabel_ = new QLabel(ct::i18n::tr("Ready"), this);
    resultLabel_->setObjectName(QStringLiteral("PanelNote"));
    root->addWidget(resultLabel_);

    auto *btnRow = new QHBoxLayout;
    applyBtn_ = new QPushButton(ct::i18n::tr("Apply FFT Filter"), this);
    applyBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelBtn_ = new QPushButton(ct::i18n::tr("Cancel"), this);
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));
    compareBtn_ = new QPushButton(ct::i18n::tr("Compare Original"), this);
    compareBtn_->setProperty("variant", QStringLiteral("secondary"));
    compareBtn_->setCheckable(true);
    undoBtn_ = new QPushButton(ct::i18n::tr("Undo"), this);
    undoBtn_->setProperty("variant", QStringLiteral("secondary"));
    redoBtn_ = new QPushButton(ct::i18n::tr("Redo"), this);
    redoBtn_->setProperty("variant", QStringLiteral("secondary"));
    btnRow->addWidget(applyBtn_, 1);
    btnRow->addWidget(cancelBtn_);
    btnRow->addWidget(compareBtn_);
    btnRow->addWidget(undoBtn_);
    btnRow->addWidget(redoBtn_);
    root->addLayout(btnRow);

    auto syncPreview = [this]() {
        const auto t = static_cast<proc::FftFilterType>(typeCombo_->currentData().toInt());
        d1Spin_->setEnabled(t == proc::FftFilterType::Bandpass || t == proc::FftFilterType::Bandstop);
        d0Spin_->setEnabled(t != proc::FftFilterType::NotchOnly);
        spectrumWidget_->setFilterPreview(t, d0Spin_->value(), d1Spin_->value(), notchRadiusSpin_->value());
    };

    connect(typeCombo_, &QComboBox::currentIndexChanged, this, [syncPreview](int) { syncPreview(); });
    connect(d0Spin_, &QDoubleSpinBox::valueChanged, this, [syncPreview](double) { syncPreview(); });
    connect(d1Spin_, &QDoubleSpinBox::valueChanged, this, [syncPreview](double) { syncPreview(); });
    connect(notchRadiusSpin_, &QDoubleSpinBox::valueChanged, this, [syncPreview](double) { syncPreview(); });
    connect(refreshSpecBtn, &QPushButton::clicked, this, [this]() {
        lastSpectrumSourceKey_.clear();
        recomputeSpectrumPreview();
    });
    connect(logScaleCheck_, &QCheckBox::toggled, this, [this](bool) {
        lastSpectrumSourceKey_.clear();
        recomputeSpectrumPreview();
    });
    connect(applyOnRawCheck_, &QCheckBox::toggled, this, [this](bool) {
        lastSpectrumSourceKey_.clear();
        recomputeSpectrumPreview();
    });
    connect(clearNotchBtn, &QPushButton::clicked, this, [this]() { spectrumWidget_->clearNotches(); });
    spectrumWidget_->onNotchesChanged = [this]() {
        notchSummaryLabel_->setText(
            ct::i18n::tr("%1 conjugate notch pairs selected (Left-click spectrum to add · Right-click to remove)")
                .arg(spectrumWidget_->notches().size()));
    };

    connect(applyBtn_, &QPushButton::clicked, this, &FftFilterDialog::runFftFilter);
    connect(cancelBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) win->cancelRunningFilter();
    });
    connect(compareBtn_, &QPushButton::toggled, this, [this](bool on) {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) win->setCompareRaw(on);
    });
    connect(undoBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->undo();
            syncButtons();
        }
    });
    connect(redoBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->redo();
            syncButtons();
        }
    });
    syncPreview();
}

void FftFilterDialog::syncActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->hasImage()) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image"));
        spectrumWidget_->setSpectrumImage({});
        lastSpectrumSourceKey_.clear();
    } else {
        targetWindowLabel_->setText(win->displayTitle());
        const QString key = QStringLiteral("%1|%2|%3|%4|%5|%6")
                                .arg(win->id())
                                .arg(win->documentInstanceId())
                                .arg(win->document() ? win->document()->sourceEpoch() : 0)
                                .arg(win->contentVersion())
                                .arg(applyOnRawCheck_ && applyOnRawCheck_->isChecked() ? 1 : 0)
                                .arg(logScaleCheck_ && logScaleCheck_->isChecked() ? 1 : 0);
        if (key != lastSpectrumSourceKey_) {
            lastSpectrumSourceKey_ = key;
            recomputeSpectrumPreview();
        }
    }
    syncButtons();
}

void FftFilterDialog::recomputeSpectrumPreview() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->document() || !win->hasImage()) {
        ++fftReqGen_;
        spectrumWidget_->setSpectrumImage({});
        return;
    }
    const auto buf = applyOnRawCheck_->isChecked()
                         ? win->document()->rawBuffer()
                         : win->document()->workingBuffer();
    if (buf.isNull()) {
        spectrumWidget_->setSpectrumImage({});
        return;
    }
    const bool useLogScale = !logScaleCheck_ || logScaleCheck_->isChecked();
    const std::uint64_t reqGen = ++fftReqGen_;
    QPointer<FftFilterDialog> guard(this);
    imaging::DisplayPreparationService::requestFftSpectrumPreview(
        imaging::ImageProcessingRuntime::instance(),
        win->documentInstanceId(),
        reqGen,
        buf,
        this,
        [guard, reqGen](imaging::PreparedFftSpectrumResult res) {
            if (!guard || reqGen != guard->fftReqGen_) return;
            guard->spectrumWidget_->setSpectrumImage(res.preview.magnitudeImage);
        },
        useLogScale);
}

proc::FftFilterOptions FftFilterDialog::collectOptions() const {
    proc::FftFilterOptions opts;
    opts.type = static_cast<proc::FftFilterType>(typeCombo_->currentData().toInt());
    opts.profile = static_cast<proc::FftFilterProfile>(profileCombo_->currentData().toInt());
    opts.d0Norm = d0Spin_->value();
    opts.d1Norm = d1Spin_->value();
    opts.butterworthOrder = orderSpin_->value();
    opts.preserveDc = preserveDcCheck_->isChecked();
    opts.notches = spectrumWidget_->notches();
    return opts;
}

void FftFilterDialog::runFftFilter() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->hasImage()) {
        resultLabel_->setText(ct::i18n::tr("Open or select an image window first"));
        return;
    }
    const auto opts = collectOptions();
    resultLabel_->setText(ct::i18n::tr("Running FFT frequency filter..."));
    QPointer<FftFilterDialog> guard(this);
    (void)win->applyCustomTaskAsync(
        [opts](const cv::Mat &in, const proc::FilterExecutionContext &ctx) {
            return proc::applyFftFilter(in, opts, ctx);
        },
        applyOnRawCheck_->isChecked(),
        {},
        [guard](const proc::FilterExecutionResult &res) {
            if (!guard) return;
            guard->resultLabel_->setText(res.ok ? res.summary : res.errorMessage);
            if (guard->onStatusFeedback) {
                guard->onStatusFeedback(res.ok ? res.summary : res.errorMessage, !res.ok && !res.canceled);
            }
            guard->syncButtons();
        },
        ct::i18n::tr("FFT Frequency Filter"));
    syncButtons();
}

void FftFilterDialog::syncButtons() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    const bool hasImg = win && win->hasImage();
    const bool busy = win && win->isFilterRunning();
    applyBtn_->setEnabled(hasImg && !busy);
    cancelBtn_->setEnabled(busy);
    const QSignalBlocker b(compareBtn_);
    compareBtn_->setEnabled(hasImg && win->canvas()->hasProcessedImage());
    compareBtn_->setChecked(hasImg && win->isComparingRaw());
    undoBtn_->setEnabled(win && win->canUndo() && !busy);
    redoBtn_->setEnabled(win && win->canRedo() && !busy);
}

} // namespace ct
