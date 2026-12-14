#include "ui/dialogs/AdvancedImageDialogs.h"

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
    setWindowTitle(QStringLiteral("校准与多帧平均"));
    setMinimumSize(340, 320);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("图像校准与多帧平均"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(QStringLiteral("无活动图像"), this);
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
    refSynthModeCombo_->addItem(QStringLiteral("算术平均 (Mean)"), static_cast<int>(proc::FrameAverageMode::Mean));
    refSynthModeCombo_->addItem(QStringLiteral("逐像素中值 (Median)"), static_cast<int>(proc::FrameAverageMode::Median));
    refSynthModeCombo_->addItem(QStringLiteral("去极值截尾平均 (Trimmed)"), static_cast<int>(proc::FrameAverageMode::TrimmedMean));
    refSynthModeCombo_->setCurrentIndex(AppSettings::instance().frameAverageMode());
    targetMeanSpin_ = new QDoubleSpinBox(dfTab);
    targetMeanSpin_->setRange(0.0, 65535.0);
    targetMeanSpin_->setDecimals(1);
    targetMeanSpin_->setValue(0.0);
    targetMeanSpin_->setMinimumWidth(116);
    targetMeanSpin_->setSpecialValueText(QStringLiteral("自动(中值)"));
    targetMeanSpin_->setToolTip(QStringLiteral("平场目标均值，设为 0 自动保持平场中值"));
    synthRow->addWidget(new QLabel(QStringLiteral("合成方式："), dfTab));
    synthRow->addWidget(refSynthModeCombo_, 1);
    synthRow->addWidget(new QLabel(QStringLiteral("平场目标："), dfTab));
    synthRow->addWidget(targetMeanSpin_);
    dfLay->addLayout(synthRow);

    // Dark Card
    auto *darkCard = new QFrame(dfTab);
    darkCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *dcLay = new QVBoxLayout(darkCard);
    dcLay->setContentsMargins(10, 8, 10, 8);
    dcLay->setSpacing(8);
    darkInfoLabel_ = new QLabel(QStringLiteral("暗场参考：未加载"), darkCard);
    darkInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    dcLay->addWidget(darkInfoLabel_);
    auto *dBtnRow = new QHBoxLayout;
    auto *dFilesBtn = new QPushButton(QStringLiteral("从多帧文件合成暗场…"), darkCard);
    dFilesBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *dWinBtn = new QPushButton(QStringLiteral("设为当前图像"), darkCard);
    dWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *dSaveBtn = new QPushButton(QStringLiteral("导出暗场…"), darkCard);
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
    flatInfoLabel_ = new QLabel(QStringLiteral("平场参考：未加载"), flatCard);
    flatInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    fcLay->addWidget(flatInfoLabel_);
    auto *fBtnRow = new QHBoxLayout;
    auto *fFilesBtn = new QPushButton(QStringLiteral("从多帧文件合成平场…"), flatCard);
    fFilesBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *fWinBtn = new QPushButton(QStringLiteral("设为当前图像"), flatCard);
    fWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *fSaveBtn = new QPushButton(QStringLiteral("导出平场…"), flatCard);
    fSaveBtn->setProperty("variant", QStringLiteral("secondary"));
    fBtnRow->addWidget(fFilesBtn, 1);
    fBtnRow->addWidget(fWinBtn);
    fBtnRow->addWidget(fSaveBtn);
    fcLay->addLayout(fBtnRow);
    dfLay->addWidget(flatCard);

    auto *applyDfRow = new QHBoxLayout;
    auto *applyDarkBtn = new QPushButton(QStringLiteral("仅暗场校正"), dfTab);
    applyDarkBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *applyFlatBtn = new QPushButton(QStringLiteral("平场校正 (含暗场)"), dfTab);
    applyFlatBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *applyAllBtn = new QPushButton(QStringLiteral("一键联合校准"), dfTab);
    applyAllBtn->setToolTip(QStringLiteral("一键依次执行暗场校正 + 平场校正 + 坏点修复"));
    applyAllBtn->setProperty("variant", QStringLiteral("primary"));
    applyDfRow->addWidget(applyDarkBtn);
    applyDfRow->addWidget(applyFlatBtn);
    applyDfRow->addWidget(applyAllBtn, 1);
    dfLay->addLayout(applyDfRow);
    dfLay->addStretch(1);
    tabs_->addTab(dfTab, QStringLiteral("暗场 / 平场校正"));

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

    defectInfoLabel_ = new QLabel(QStringLiteral("坏点图 (BPM)：未生成/未加载"), bpmCard);
    defectInfoLabel_->setObjectName(QStringLiteral("PanelValue"));
    bf->addRow(defectInfoLabel_);

    auto *chkRow = new QHBoxLayout;
    detDeadCheck_ = new QCheckBox(QStringLiteral("死点/低响应"), bpmCard);
    detDeadCheck_->setChecked(true);
    detHotCheck_ = new QCheckBox(QStringLiteral("热点/饱和"), bpmCard);
    detHotCheck_->setChecked(true);
    detLocalCheck_ = new QCheckBox(QStringLiteral("局部 σ 异常"), bpmCard);
    detLocalCheck_->setChecked(true);
    detLinesCheck_ = new QCheckBox(QStringLiteral("整行/整列坏线"), bpmCard);
    detLinesCheck_->setChecked(true);
    chkRow->addWidget(detDeadCheck_);
    chkRow->addWidget(detHotCheck_);
    chkRow->addWidget(detLocalCheck_);
    chkRow->addWidget(detLinesCheck_);
    bf->addRow(QStringLiteral("检测项："), chkRow);

    detSigmaSpin_ = new QDoubleSpinBox(bpmCard);
    detSigmaSpin_->setRange(2.5, 20.0);
    detSigmaSpin_->setSingleStep(0.5);
    detSigmaSpin_->setDecimals(1);
    detSigmaSpin_->setValue(6.0);
    detSigmaSpin_->setSuffix(QStringLiteral(" σ"));
    bf->addRow(QStringLiteral("异常检测阈值："), detSigmaSpin_);

    repairModeCombo_ = new QComboBox(bpmCard);
    repairModeCombo_->addItem(QStringLiteral("坏线感知方向插值 + 邻域中值（推荐）"),
                              static_cast<int>(proc::DefectRepairMode::DirectionalLineAware));
    repairModeCombo_->addItem(QStringLiteral("3×3 有效邻域中值"),
                              static_cast<int>(proc::DefectRepairMode::NeighborMedian3x3));
    repairModeCombo_->addItem(QStringLiteral("5×5 有效邻域中值"),
                              static_cast<int>(proc::DefectRepairMode::NeighborMedian5x5));
    bf->addRow(QStringLiteral("坏点修复插值："), repairModeCombo_);

    previewOverlayCheck_ = new QCheckBox(QStringLiteral("在当前画布标红高亮预览坏点（非破坏性）"), bpmCard);
    bf->addRow(previewOverlayCheck_);
    bpmLay->addWidget(bpmCard);

    auto *bpmBtnRow1 = new QHBoxLayout;
    auto *detectBtn = new QPushButton(QStringLiteral("自动检测生成坏点图"), bpmTab);
    detectBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *loadBpmBtn = new QPushButton(QStringLiteral("导入 BPM 掩膜…"), bpmTab);
    loadBpmBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *saveBpmBtn = new QPushButton(QStringLiteral("导出 BPM 掩膜…"), bpmTab);
    saveBpmBtn->setProperty("variant", QStringLiteral("secondary"));
    bpmBtnRow1->addWidget(detectBtn, 1);
    bpmBtnRow1->addWidget(loadBpmBtn);
    bpmBtnRow1->addWidget(saveBpmBtn);
    bpmLay->addLayout(bpmBtnRow1);

    auto *applyBpmBtn = new QPushButton(QStringLiteral("对当前图像执行坏点修复（支持撤销）"), bpmTab);
    applyBpmBtn->setProperty("variant", QStringLiteral("primary"));
    bpmLay->addWidget(applyBpmBtn);
    bpmLay->addStretch(1);
    tabs_->addTab(bpmTab, QStringLiteral("坏点图与修复"));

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
    avgModeCombo_->addItem(QStringLiteral("算术平均 (Mean)"), static_cast<int>(proc::FrameAverageMode::Mean));
    avgModeCombo_->addItem(QStringLiteral("逐像素中值 (Median)"), static_cast<int>(proc::FrameAverageMode::Median));
    avgModeCombo_->addItem(QStringLiteral("去极值截尾平均 (Trimmed Mean)"), static_cast<int>(proc::FrameAverageMode::TrimmedMean));
    avgModeCombo_->setCurrentIndex(AppSettings::instance().frameAverageMode());
    of->addRow(QStringLiteral("离线多帧合并模式："), avgModeCombo_);

    avgOpenNewWinCheck_ = new QCheckBox(QStringLiteral("在新图像窗口打开多帧平均结果"), offCard);
    avgOpenNewWinCheck_->setChecked(true);
    of->addRow(avgOpenNewWinCheck_);

    auto *offBtnRow = new QHBoxLayout;
    auto *avgFilesBtn = new QPushButton(QStringLiteral("选择多帧磁盘文件平均…"), offCard);
    avgFilesBtn->setProperty("variant", QStringLiteral("primary"));
    auto *avgWinsBtn = new QPushButton(QStringLiteral("合并当前已打开同尺寸窗口"), offCard);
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
        QStringLiteral("实时预览流宿主机软校正与滑动帧平均（仅影响当前窗口预览，绝不修改 RunStore 落盘原始帧）"),
        liveCard);
    liveNote->setObjectName(QStringLiteral("PanelNote"));
    liveNote->setWordWrap(true);
    lf->addRow(liveNote);

    auto *liveChkRow = new QHBoxLayout;
    liveDarkCheck_ = new QCheckBox(QStringLiteral("实时暗场"), liveCard);
    liveFlatCheck_ = new QCheckBox(QStringLiteral("实时平场"), liveCard);
    liveDefectCheck_ = new QCheckBox(QStringLiteral("实时坏点"), liveCard);
    liveChkRow->addWidget(liveDarkCheck_);
    liveChkRow->addWidget(liveFlatCheck_);
    liveChkRow->addWidget(liveDefectCheck_);
    lf->addRow(QStringLiteral("预览软校正："), liveChkRow);

    auto *slideRow = new QHBoxLayout;
    liveSlideAvgCheck_ = new QCheckBox(QStringLiteral("启用实时滑动帧平均"), liveCard);
    liveSlideWinSpin_ = new QSpinBox(liveCard);
    liveSlideWinSpin_->setRange(2, 64);
    liveSlideWinSpin_->setValue(4);
    liveSlideWinSpin_->setSuffix(QStringLiteral(" 帧"));
    auto *resetSlideBtn = new QPushButton(QStringLiteral("清空累积"), liveCard);
    resetSlideBtn->setProperty("variant", QStringLiteral("secondary"));
    slideRow->addWidget(liveSlideAvgCheck_);
    slideRow->addWidget(liveSlideWinSpin_);
    slideRow->addWidget(resetSlideBtn);
    lf->addRow(QStringLiteral("滑动帧平均："), slideRow);
    avgLay->addWidget(liveCard);
    avgLay->addStretch(1);
    tabs_->addTab(avgTab, QStringLiteral("多帧平均与实时预览"));

    root->addWidget(tabs_, 1);

    statusLabel_ = new QLabel(QStringLiteral("就绪"), this);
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
            this, QStringLiteral("导入坏点掩膜"), AppSettings::instance().lastImageDirectory(),
            io::openImageDialogFilter());
        if (path.isEmpty()) return;
        const QString fileName = QFileInfo(path).fileName();
        // Acquire a defect-only serial immediately so older auto-detects are superseded
        // without incrementing epoch_ or canceling queued dark/flat reference updates.
        const auto request = proc::CalibrationWorkspace::instance().beginDefectUpdate();
        statusLabel_->setText(QStringLiteral("正在后台导入坏点图：%1…").arg(fileName));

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
                    guard->statusLabel_->setText(QStringLiteral("坏点导入已取消或工作区已变更"));
                }
                return;
            }
            if (!out.ok) {
                guard->statusLabel_->setText(
                    out.errorMessage.isEmpty() ? QStringLiteral("坏点掩膜导入失败") : out.errorMessage);
                return;
            }
            guard->refreshMapSummary();
            guard->updateDefectOverlayOnCanvas();
            guard->statusLabel_->setText(QStringLiteral("已导入坏点图：%1").arg(fileName));
            if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
        };
        const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
        if (handle.valid()) {
            *taskIdBox = onTaskBegin
                             ? onTaskBegin(QStringLiteral("导入坏点图"), -1, [handle]() {
                                   imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                               })
                             : 0;
            if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
        } else {
            statusLabel_->setText(QStringLiteral("无法启动后台坏点导入任务"));
        }
    });
    connect(saveBpmBtn, &QPushButton::clicked, this, [this]() {
        const auto maps = proc::CalibrationWorkspace::instance().maps();
        if (!maps.hasDefectMap()) {
            statusLabel_->setText(QStringLiteral("当前没有可导出的坏点图"));
            return;
        }
        const QString path = QFileDialog::getSaveFileName(
            this, QStringLiteral("导出坏点掩膜 PNG"), QStringLiteral("defect_map.png"),
            QStringLiteral("PNG (*.png)"));
        if (path.isEmpty()) return;
        QString err;
        if (proc::saveDefectMaskFile(maps.defectMask8U, path, &err)) {
            statusLabel_->setText(QStringLiteral("已导出坏点掩膜至 %1").arg(path));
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
            statusLabel_->setText(QStringLiteral("已清空当前窗口实时滑动帧平均缓存"));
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
        targetWindowLabel_->setText(QStringLiteral("无活动图像"));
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
            QStringLiteral("暗场参考：%1×%2 · %3 帧 · 均值 %4 (%5)")
                .arg(maps.darkMap32F.cols).arg(maps.darkMap32F.rows)
                .arg(maps.darkFrameCount)
                .arg(cv::mean(maps.darkMap32F)[0], 0, 'f', 1)
                .arg(maps.darkSourceLabel));
    } else {
        darkInfoLabel_->setText(QStringLiteral("暗场参考：未加载"));
    }
    if (maps.hasFlat()) {
        flatInfoLabel_->setText(
            QStringLiteral("平场参考：%1×%2 · %3 帧 · 目标均值 %4 (%5)")
                .arg(maps.flatMap32F.cols).arg(maps.flatMap32F.rows)
                .arg(maps.flatFrameCount)
                .arg(maps.targetFlatMean, 0, 'f', 1)
                .arg(maps.flatSourceLabel));
    } else {
        flatInfoLabel_->setText(QStringLiteral("平场参考：未加载"));
    }
    if (maps.hasDefectMap()) {
        defectInfoLabel_->setText(
            QStringLiteral("坏点图：%1×%2 · 坏点 %3 px · 坏行 %4 · 坏列 %5 (%6)")
                .arg(maps.defectMask8U.cols).arg(maps.defectMask8U.rows)
                .arg(maps.defectPixelCount)
                .arg(maps.badRowCount)
                .arg(maps.badColCount)
                .arg(maps.defectSourceLabel));
    } else {
        defectInfoLabel_->setText(QStringLiteral("坏点图 (BPM)：未生成/未加载"));
    }
}

void CalibrationDialog::loadOrBuildDark(bool fromActiveWindow) {
    std::vector<imaging::ImageBuffer> memFrames;
    QStringList filePaths;
    QString label;
    if (fromActiveWindow) {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->hasImage() || !win->document()) {
            statusLabel_->setText(QStringLiteral("请先打开一幅暗场图像窗口"));
            return;
        }
        memFrames.push_back(win->document()->rawBuffer());
        label = win->displayTitle();
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, QStringLiteral("选择一幅或多幅暗场图像（将自动合成主暗场）"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.isEmpty()) return;
        label = filePaths.size() == 1 ? QFileInfo(filePaths.first()).fileName()
                                      : QStringLiteral("%1 帧合成").arg(filePaths.size());
    }
    const auto mode = static_cast<proc::FrameAverageMode>(refSynthModeCombo_->currentData().toInt());
    const double targetMean = targetMeanSpin_->value();
    const auto request = proc::CalibrationWorkspace::instance().beginReferenceUpdate(
        proc::CalibrationReferenceKind::Dark);
    statusLabel_->setText(QStringLiteral("正在后台合成主暗场参考…"));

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
            filePaths.size() > 1 ? QStringLiteral("%1 帧合成").arg(frames.size()) : label};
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
            if (guard->activeCalibTaskIds_.isEmpty()) guard->statusLabel_->setText(QStringLiteral("参考合成已取消或工作区已变更"));
            return;
        }
        if (!out.ok) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? QStringLiteral("主暗场合成失败") : out.errorMessage);
            return;
        }
        guard->refreshMapSummary();
        guard->statusLabel_->setText(QStringLiteral("主暗场参考已更新"));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(QStringLiteral("合成主暗场"), 5, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    } else {
        statusLabel_->setText(QStringLiteral("无法启动后台主暗场合成任务"));
    }
}

void CalibrationDialog::loadOrBuildFlat(bool fromActiveWindow) {
    std::vector<imaging::ImageBuffer> memFrames;
    QStringList filePaths;
    QString label;
    if (fromActiveWindow) {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->hasImage() || !win->document()) {
            statusLabel_->setText(QStringLiteral("请先打开一幅平场/空气参考图像窗口"));
            return;
        }
        memFrames.push_back(win->document()->rawBuffer());
        label = win->displayTitle();
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, QStringLiteral("选择一幅或多幅平场图像（将自动合成主平场）"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.isEmpty()) return;
        label = filePaths.size() == 1 ? QFileInfo(filePaths.first()).fileName()
                                      : QStringLiteral("%1 帧合成").arg(filePaths.size());
    }
    const auto mode = static_cast<proc::FrameAverageMode>(refSynthModeCombo_->currentData().toInt());
    const double targetMean = targetMeanSpin_->value();
    const auto request = proc::CalibrationWorkspace::instance().beginReferenceUpdate(
        proc::CalibrationReferenceKind::Flat);
    statusLabel_->setText(QStringLiteral("正在后台合成主平场参考…"));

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
            filePaths.size() > 1 ? QStringLiteral("%1 帧合成").arg(frames.size()) : label};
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
            if (guard->activeCalibTaskIds_.isEmpty()) guard->statusLabel_->setText(QStringLiteral("参考合成已取消或工作区已变更"));
            return;
        }
        if (!out.ok) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? QStringLiteral("主平场合成失败") : out.errorMessage);
            return;
        }
        guard->refreshMapSummary();
        guard->statusLabel_->setText(QStringLiteral("主平场参考与增益图已更新"));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(QStringLiteral("合成主平场"), 5, [handle]() {
                               imaging::ImageProcessingRuntime::instance().cancelJob(handle);
                           })
                         : 0;
        if (*taskIdBox != 0) activeCalibTaskIds_.append(*taskIdBox);
    } else {
        statusLabel_->setText(QStringLiteral("无法启动后台主平场合成任务"));
    }
}

void CalibrationDialog::exportMasterMap(bool isFlat) {
    const auto maps = proc::CalibrationWorkspace::instance().maps();
    const cv::Mat &src32 = isFlat ? maps.flatMap32F : maps.darkMap32F;
    if (src32.empty()) {
        statusLabel_->setText(isFlat ? QStringLiteral("尚无主平场可导出") : QStringLiteral("尚无主暗场可导出"));
        return;
    }
    const QString path = QFileDialog::getSaveFileName(
        this, isFlat ? QStringLiteral("导出主平场参考") : QStringLiteral("导出主暗场参考"),
        isFlat ? QStringLiteral("master_flat.tif") : QStringLiteral("master_dark.tif"),
        QStringLiteral("无损 TIFF (*.tif *.tiff)"));
    if (path.isEmpty()) return;
    cv::Mat outMat;
    src32.convertTo(outMat, maps.sourceDepth);
    io::SaveLosslessTiffOptions sopts;
    sopts.validBits = (maps.sourceDepth == CV_16U) ? 16 : 8;
    QString err;
    if (io::saveLosslessTiffFile(path, proc::cvMatToQImageCopy(outMat), sopts, &err)) {
        statusLabel_->setText(QStringLiteral("已导出至 %1").arg(path));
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
        statusLabel_->setText(QStringLiteral("请先加载暗场/平场或打开一幅活动图像再执行坏点检测"));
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
    statusLabel_->setText(QStringLiteral("正在后台执行坏点与坏线检测…"));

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
            out.errorMessage = QStringLiteral("请先加载暗场/平场或打开一幅活动图像再执行坏点检测");
            return;
        }
        int badRows = 0, badCols = 0;
        cv::Mat mask = proc::detectDefectMap(dark32, flat32, singleMat, opts, &badRows, &badCols);
        if (mask.empty()) {
            out.ok = false;
            out.errorMessage = QStringLiteral("坏点检测失败");
            return;
        }
        const QString label = QStringLiteral("自动检测 (%1σ)").arg(sigmaVal, 0, 'f', 1);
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
                guard->statusLabel_->setText(QStringLiteral("坏点检测已取消或坏点图已更新"));
            }
            return;
        }
        if (!out.ok || !out.payload) {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? QStringLiteral("坏点检测失败") : out.errorMessage);
            return;
        }
        auto payload = std::static_pointer_cast<DefectDetectPayload>(out.payload);
        guard->refreshMapSummary();
        guard->previewOverlayCheck_->setChecked(true);
        guard->updateDefectOverlayOnCanvas();
        guard->statusLabel_->setText(
            QStringLiteral("坏点检测完成：检出 %1 个坏点，%2 坏行，%3 坏列")
                .arg(payload->defectCount).arg(payload->badRows).arg(payload->badCols));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(QStringLiteral("自动检测坏点"), -1, [handle]() {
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
        statusLabel_->setText(QStringLiteral("请先打开或选中一幅目标图像窗口"));
        return;
    }
    auto maps = proc::CalibrationWorkspace::instance().maps();
    if (flat && targetMeanSpin_->value() > 1.0 && maps.hasFlat()) {
        maps.rebuildGainMap(targetMeanSpin_->value());
    }
    const cv::Size targetSz(win->canvas()->imageSize().width(), win->canvas()->imageSize().height());
    if (dark && !flat && (!maps.hasDark() || maps.darkMap32F.size() != targetSz)) {
        statusLabel_->setText(QStringLiteral("缺少与当前图像同尺寸的暗场参考图"));
        return;
    }
    if (flat && (!maps.hasFlat() || maps.gainMap32F.size() != targetSz)) {
        statusLabel_->setText(QStringLiteral("缺少与当前图像同尺寸的平场参考图"));
        return;
    }
    if (defect && !dark && !flat && (!maps.hasDefectMap() || maps.defectMask8U.size() != targetSz)) {
        statusLabel_->setText(QStringLiteral("缺少与当前图像同尺寸的坏点图（请先点击自动检测或导入 BPM）"));
        return;
    }

    proc::LiveCalibrationOptions opts;
    opts.enableDark = dark && maps.hasDark() && maps.darkMap32F.size() == targetSz;
    opts.enableFlat = flat && maps.hasFlat() && maps.gainMap32F.size() == targetSz;
    opts.enableDefect = defect && maps.hasDefectMap() && maps.defectMask8U.size() == targetSz;
    opts.defectRepairMode = static_cast<proc::DefectRepairMode>(repairModeCombo_->currentData().toInt());

    QStringList names;
    if (opts.enableDark) names << QStringLiteral("暗场");
    if (opts.enableFlat) names << QStringLiteral("平场");
    if (opts.enableDefect) names << QStringLiteral("坏点");
    const QString title = names.join(QStringLiteral("+")) + QStringLiteral("校正");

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
            r.summary = title + QStringLiteral("完成");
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
            statusLabel_->setText(QStringLiteral("有效同尺寸图像不足 2 帧"));
            return;
        }
    } else {
        filePaths = QFileDialog::getOpenFileNames(
            this, QStringLiteral("选择多帧同尺寸图像执行平均"),
            AppSettings::instance().calibrationDirectory().isEmpty()
                ? AppSettings::instance().lastImageDirectory() : AppSettings::instance().calibrationDirectory(),
            io::openImageDialogFilter());
        if (filePaths.size() < 2) {
            statusLabel_->setText(QStringLiteral("请至少选择 2 幅图像"));
            return;
        }
    }

    proc::FrameAverageOptions opts;
    opts.mode = static_cast<proc::FrameAverageMode>(avgModeCombo_->currentData().toInt());
    const bool openNewWin = avgOpenNewWinCheck_->isChecked();
    statusLabel_->setText(QStringLiteral("正在后台执行多帧平均…"));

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
            out.errorMessage = QStringLiteral("有效同尺寸图像不足 2 帧");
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
            const QString msg = out.errorMessage.isEmpty() ? QStringLiteral("多帧平均失败") : out.errorMessage;
            guard->statusLabel_->setText(msg);
            if (guard->onStatusFeedback) guard->onStatusFeedback(msg, true);
            return;
        }
        auto payload = std::static_pointer_cast<FrameAvgPayload>(out.payload);
        if (openNewWin && guard->createWindowCb_) {
            guard->createWindowCb_(payload->res.outputImage,
                                   QStringLiteral("多帧平均 (%1帧)").arg(payload->frameCount),
                                   payload->res.summary);
        } else if (auto *win = guard->activeWindowGetter_ ? guard->activeWindowGetter_() : nullptr) {
            if (win->hasImage()) {
                win->commitExternalResultUndoable(payload->res.outputImage,
                                                  QStringLiteral("多帧平均"),
                                                  payload->res.summary);
            } else {
                win->openInMemoryImage(payload->res.outputImage,
                                       QStringLiteral("多帧平均"),
                                       payload->res.summary);
            }
        }
        guard->statusLabel_->setText(payload->res.summary);
        if (guard->onStatusFeedback) guard->onStatusFeedback(payload->res.summary, false);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (handle.valid()) {
        *taskIdBox = onTaskBegin
                         ? onTaskBegin(QStringLiteral("离线多帧平均"), 5, [handle]() {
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
    statusLabel_->setText(QStringLiteral("已更新当前窗口实时预览管线配置（原始采集落盘数据不受影响）"));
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
            p.drawText(r, Qt::AlignCenter, QStringLiteral("无活动图像频谱"));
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
    setWindowTitle(QStringLiteral("FFT 频域滤波"));
    setMinimumSize(360, 320);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(QStringLiteral("2D 傅里叶频域滤波"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(QStringLiteral("无活动图像"), this);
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
        QStringLiteral("左键添加对称陷波点 · 右键移除"), specCard);
    notchSummaryLabel_->setObjectName(QStringLiteral("PanelNote"));
    notchSummaryLabel_->setWordWrap(true);
    auto *specBtnRow = new QHBoxLayout;
    auto *refreshSpecBtn = new QPushButton(QStringLiteral("刷新频谱"), specCard);
    refreshSpecBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *clearNotchBtn = new QPushButton(QStringLiteral("清空陷波点"), specCard);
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
    typeCombo_->addItem(QStringLiteral("低通滤波 (Lowpass)"), static_cast<int>(proc::FftFilterType::Lowpass));
    typeCombo_->addItem(QStringLiteral("高通滤波 (Highpass)"), static_cast<int>(proc::FftFilterType::Highpass));
    typeCombo_->addItem(QStringLiteral("带通滤波 (Bandpass)"), static_cast<int>(proc::FftFilterType::Bandpass));
    typeCombo_->addItem(QStringLiteral("带阻滤波 (Bandstop)"), static_cast<int>(proc::FftFilterType::Bandstop));
    typeCombo_->addItem(QStringLiteral("仅陷波去条纹 (Notch)"), static_cast<int>(proc::FftFilterType::NotchOnly));
    pf->addRow(QStringLiteral("滤波类型："), typeCombo_);

    profileCombo_ = new QComboBox(paramCard);
    profileCombo_->addItem(QStringLiteral("巴特沃斯 (Butterworth)"), static_cast<int>(proc::FftFilterProfile::Butterworth));
    profileCombo_->addItem(QStringLiteral("高斯 (Gaussian)"), static_cast<int>(proc::FftFilterProfile::Gaussian));
    profileCombo_->addItem(QStringLiteral("理想 (Ideal)"), static_cast<int>(proc::FftFilterProfile::Ideal));
    pf->addRow(QStringLiteral("滚降特性："), profileCombo_);

    d0Spin_ = new QDoubleSpinBox(paramCard);
    d0Spin_->setRange(0.01, 0.90);
    d0Spin_->setSingleStep(0.02);
    d0Spin_->setDecimals(3);
    d0Spin_->setValue(0.25);
    pf->addRow(QStringLiteral("截止频率 D0："), d0Spin_);

    d1Spin_ = new QDoubleSpinBox(paramCard);
    d1Spin_->setRange(0.02, 0.98);
    d1Spin_->setSingleStep(0.02);
    d1Spin_->setDecimals(3);
    d1Spin_->setValue(0.45);
    pf->addRow(QStringLiteral("上截止频率 D1："), d1Spin_);

    orderSpin_ = new QSpinBox(paramCard);
    orderSpin_->setRange(1, 8);
    orderSpin_->setValue(2);
    pf->addRow(QStringLiteral("巴特沃斯阶数："), orderSpin_);

    notchRadiusSpin_ = new QDoubleSpinBox(paramCard);
    notchRadiusSpin_->setRange(0.005, 0.20);
    notchRadiusSpin_->setSingleStep(0.005);
    notchRadiusSpin_->setDecimals(3);
    notchRadiusSpin_->setValue(0.035);
    pf->addRow(QStringLiteral("陷波半径："), notchRadiusSpin_);

    preserveDcCheck_ = new QCheckBox(QStringLiteral("保留直流分量 (DC)"), paramCard);
    preserveDcCheck_->setChecked(true);
    pf->addRow(preserveDcCheck_);

    logScaleCheck_ = new QCheckBox(QStringLiteral("对数频谱显示 (Log)"), paramCard);
    logScaleCheck_->setObjectName(QStringLiteral("FftLogScaleCheck"));
    logScaleCheck_->setChecked(AppSettings::instance().fftLogScaleDefault());
    pf->addRow(logScaleCheck_);

    applyOnRawCheck_ = new QCheckBox(QStringLiteral("基于原始图像执行"), paramCard);
    applyOnRawCheck_->setChecked(AppSettings::instance().defaultApplyOnRaw());
    pf->addRow(applyOnRawCheck_);
    bodyRow->addWidget(paramCard);
    root->addLayout(bodyRow, 1);

    resultLabel_ = new QLabel(QStringLiteral("就绪"), this);
    resultLabel_->setObjectName(QStringLiteral("PanelNote"));
    root->addWidget(resultLabel_);

    auto *btnRow = new QHBoxLayout;
    applyBtn_ = new QPushButton(QStringLiteral("执行 FFT 频域滤波"), this);
    applyBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelBtn_ = new QPushButton(QStringLiteral("取消"), this);
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));
    compareBtn_ = new QPushButton(QStringLiteral("原图对比"), this);
    compareBtn_->setProperty("variant", QStringLiteral("secondary"));
    compareBtn_->setCheckable(true);
    undoBtn_ = new QPushButton(QStringLiteral("撤销"), this);
    undoBtn_->setProperty("variant", QStringLiteral("secondary"));
    redoBtn_ = new QPushButton(QStringLiteral("重做"), this);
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
            QStringLiteral("已选 %1 对共轭对称陷波点（左键频谱添加 · 右键移除）")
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
        targetWindowLabel_->setText(QStringLiteral("无活动图像"));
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
        resultLabel_->setText(QStringLiteral("请先打开或选中一幅图像窗口"));
        return;
    }
    const auto opts = collectOptions();
    resultLabel_->setText(QStringLiteral("正在执行 FFT 频域滤波…"));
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
        QStringLiteral("FFT 频域滤波"));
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
