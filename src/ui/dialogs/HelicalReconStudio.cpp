#include "ui/dialogs/HelicalReconStudio.h"
#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "AppSettings.h"
#include "i18n/TranslatorLoader.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/recon/ReconScheduler.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/DeviceCenterHelpers.h"
#include "ui/theme/IconManager.h"

#include <QApplication>
#include <QBoxLayout>
#include <QCloseEvent>
#include <QDir>
#include <QFileDialog>
#include <QHBoxLayout>
#include <QMessageBox>
#include <QResizeEvent>
#include <QSplitter>
#include <QStandardPaths>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ct::detail {
namespace {

QString formatHardwareSummary(const helical::HardwareCaps &caps) {
    const double freeRamGb = static_cast<double>(caps.freeRamBytes) / (1024.0 * 1024.0 * 1024.0);
    const double totRamGb = static_cast<double>(caps.totalRamBytes) / (1024.0 * 1024.0 * 1024.0);
    QStringList parts;
    if (!caps.gpus.empty()) {
        for (const auto &g : caps.gpus) {
            const double freeV = static_cast<double>(g.freeVramBytes) / (1024.0 * 1024.0 * 1024.0);
            const double totV = static_cast<double>(g.totalVramBytes) / (1024.0 * 1024.0 * 1024.0);
            parts << QStringLiteral("GPU%1: %2 (CC %3.%4 · %5/%6 GB VRAM)")
                         .arg(g.deviceId)
                         .arg(g.name)
                         .arg(g.ccMajor)
                         .arg(g.ccMinor)
                         .arg(freeV, 0, 'f', 1)
                         .arg(totV, 0, 'f', 1);
        }
    } else {
        parts << ct::i18n::tr("CUDA GPU: None (CPU Fallback)");
    }
    parts << ct::i18n::tr("CPU: %1 threads · RAM: %2 / %3 GB free")
                 .arg(caps.logicalCpuCores)
                 .arg(freeRamGb, 0, 'f', 1)
                 .arg(totRamGb, 0, 'f', 1);
    return parts.join(QLatin1Char('\n'));
}

} // namespace

HelicalReconStudioDialog::HelicalReconStudioDialog(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("HelicalReconStudio"));
    setWindowTitle(ct::i18n::tr("CT Reconstruction Studio (CBCT / Helical)"));
    setMinimumSize(360, 360);

    hwCaps_ = recon::probeUnifiedHardwareCaps();

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 10);
    root->setSpacing(8);

    auto *header = ui::buildPanelHeader(
        ct::i18n::tr("CT Reconstruction"),
        ct::i18n::tr("Unified LLNL/LEAP CBCT and Native Katsevich Helical engine · Orthogonal ROI · Two-stage COR"),
        &statusLed_, &statusBadge_, this);
    root->addWidget(header);
    ui::setPropertyIfChanged(statusLed_, "status", QStringLiteral("ready"));
    ui::setTextIfChanged(statusBadge_, ct::i18n::tr("Idle"));

    root->addWidget(buildModalityBar());

    buildParameterTabs();
    buildWorkspaceAndFooter();

    // Free splitter (auto-switches Horizontal <-> Vertical when docked in a narrow split pane)
    mainSplitter_ = new QSplitter(Qt::Horizontal, this);
    mainSplitter_->setObjectName(QStringLiteral("HelicalMainSplitter"));
    mainSplitter_->setChildrenCollapsible(false);
    mainSplitter_->setHandleWidth(6);
    mainSplitter_->addWidget(paramTabs_);

    // Free vertical splitter on right between preview viewports and collapsible COR strip
    rightSplitter_ = new QSplitter(Qt::Vertical, mainSplitter_);
    rightSplitter_->setObjectName(QStringLiteral("HelicalRightSplitter"));
    rightSplitter_->setChildrenCollapsible(false);
    rightSplitter_->setHandleWidth(6);
    rightSplitter_->addWidget(viewTabs_);
    rightSplitter_->addWidget(corStripPanel_);
    rightSplitter_->setStretchFactor(0, 4);
    rightSplitter_->setStretchFactor(1, 1);
    rightSplitter_->setSizes({560, 175});

    mainSplitter_->addWidget(rightSplitter_);
    mainSplitter_->setStretchFactor(0, 0);
    mainSplitter_->setStretchFactor(1, 1);
    mainSplitter_->setSizes({470, 910});

    root->addWidget(mainSplitter_, 1);
    root->addWidget(ui::createDividerLine(this));

    auto *progRow = new QHBoxLayout;
    progRow->setSpacing(10);
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);
    progressBar_->setTextVisible(true);
    progressBar_->setMinimumWidth(110);
    progressBar_->setMaximumWidth(320);
    telemetryLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progRow->addWidget(progressBar_);
    progRow->addWidget(telemetryLabel_, 1);
    root->addLayout(progRow);

    // Responsive 2-group footer: 1 horizontal row when wide, 2 crisp rows in narrow split panes so Stop never clips
    auto *primaryBtnGroup = new QWidget(this);
    auto *primaryRow = new QHBoxLayout(primaryBtnGroup);
    primaryRow->setContentsMargins(0, 0, 0, 0);
    primaryRow->setSpacing(6);
    primaryRow->addWidget(loadBtn_);
    primaryRow->addWidget(autoCorBtn_);
    primaryRow->addWidget(previewBtn_);
    primaryRow->addWidget(openMainBtn_);
    primaryRow->addStretch(1);

    auto *exportBtnGroup = new QWidget(this);
    auto *exportRow = new QHBoxLayout(exportBtnGroup);
    exportRow->setContentsMargins(0, 0, 0, 0);
    exportRow->setSpacing(6);
    exportRow->addStretch(1);
    exportRow->addWidget(exportBtn_);
    exportRow->addWidget(stopBtn_);

    footerButtonsLayout_ = new QBoxLayout(QBoxLayout::LeftToRight);
    footerButtonsLayout_->setContentsMargins(0, 0, 0, 0);
    footerButtonsLayout_->setSpacing(6);
    footerButtonsLayout_->addWidget(primaryBtnGroup, 1);
    footerButtonsLayout_->addWidget(exportBtnGroup, 0);
    root->addLayout(footerButtonsLayout_);

    hwDetectedLabel_->setText(formatHardwareSummary(hwCaps_));
    updateModalityControlStates();
    refreshScheduleSummary();
    setBusyState(false, ct::i18n::tr("Ready"));
}

HelicalReconStudioDialog::~HelicalReconStudioDialog() {
    if (dialogAlive_) dialogAlive_->store(false);
    if (cancelFlag_) cancelFlag_->store(true);
    if (hooks_.finishTask && activeShellTaskId_ > 0) {
        hooks_.finishTask(activeShellTaskId_);
        activeShellTaskId_ = 0;
    }
    helical::clearHelicalProjectionCache();
}

void HelicalReconStudioDialog::buildWorkspaceAndFooter() {
    viewTabs_ = new QTabWidget(this);
    viewTabs_->setObjectName(QStringLiteral("HelicalViewTabs"));
    viewTabs_->setMinimumHeight(150);

    // View Tab 0: VG-style side-by-side 4-angle dual-overlay ROI canvases (0°+180° Y-Z and 90°+270° X-Z)
    auto *scoutPage = new QWidget(viewTabs_);
    auto *scoutCol = new QVBoxLayout(scoutPage);
    scoutCol->setContentsMargins(6, 6, 6, 6);
    scoutCol->setSpacing(6);

    auto *scoutBar = new QHBoxLayout;
    scoutBar->setSpacing(8);
    auto *modeLbl = new QLabel(ct::i18n::tr("Overlay Mode"), scoutPage);
    modeLbl->setObjectName(QStringLiteral("PanelField"));
    scoutOverlayCombo_ = new QComboBox(scoutPage);
    scoutOverlayCombo_->setObjectName(QStringLiteral("HelicalScoutOverlayCombo"));
    scoutOverlayCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    scoutOverlayCombo_->setMinimumContentsLength(14);
    scoutOverlayCombo_->setMinimumWidth(140);
    scoutOverlayCombo_->setMaximumWidth(330);
    scoutOverlayCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    scoutOverlayCombo_->addItem(ct::i18n::tr("Max Envelope (Primary + Mirrored Recommended)"),
                                static_cast<int>(OrthogonalRoiCanvas::OverlayMode::MaxEnvelope));
    scoutOverlayCombo_->addItem(ct::i18n::tr("Dual Color (Cyan Primary + Amber Mirrored)"),
                                static_cast<int>(OrthogonalRoiCanvas::OverlayMode::DualColor));
    scoutOverlayCombo_->addItem(ct::i18n::tr("Primary Angles Only"),
                                static_cast<int>(OrthogonalRoiCanvas::OverlayMode::PrimaryOnly));
    scoutOverlayCombo_->addItem(ct::i18n::tr("Mirrored Opposite Only"),
                                static_cast<int>(OrthogonalRoiCanvas::OverlayMode::OppositeOnly));
    connect(scoutOverlayCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        const auto m = static_cast<OrthogonalRoiCanvas::OverlayMode>(scoutOverlayCombo_->currentData().toInt());
        if (front0Canvas_) front0Canvas_->setOverlayMode(m);
        if (side90Canvas_) side90Canvas_->setOverlayMode(m);
    });

    auto *expandRoiBtn = new QPushButton(ct::i18n::tr("Expand ROI +5%"), scoutPage);
    expandRoiBtn->setAutoDefault(false);
    expandRoiBtn->setToolTip(ct::i18n::tr("Expand X and Y ROI bounds outward by 5% for extra anti-clipping margin"));
    connect(expandRoiBtn, &QPushButton::clicked, this, [this]() {
        auto roi = readRoiFromUi();
        const double dx = 0.05 * std::max(4.0, roi.widthMm());
        const double dy = 0.05 * std::max(4.0, roi.heightMm());
        const double uLo = lastScouts_.ok ? lastScouts_.uMinMm : -500.0;
        const double uHi = lastScouts_.ok ? lastScouts_.uMaxMm : 500.0;
        roi.xMinMm = std::max(uLo, roi.xMinMm - dx);
        roi.xMaxMm = std::min(uHi, roi.xMaxMm + dx);
        roi.yMinMm = std::max(uLo, roi.yMinMm - dy);
        roi.yMaxMm = std::min(uHi, roi.yMaxMm + dy);
        applyRoiToUi(roi);
    });

    scoutHintLabel_ = new QLabel(
        ct::i18n::tr("Blue=PI-valid Z · Frame outer silhouette"),
        scoutPage);
    scoutHintLabel_->setObjectName(QStringLiteral("PanelNote"));
    scoutHintLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    scoutHintLabel_->setToolTip(
        ct::i18n::tr("Frame outer silhouette of 0°+180° & 90°+270° overlays to prevent cone-beam clipping. Blue lines = PI-valid Z; amber line = Preview Z."));

    scoutBar->addWidget(modeLbl);
    scoutBar->addWidget(scoutOverlayCombo_);
    scoutBar->addWidget(expandRoiBtn);
    scoutBar->addWidget(scoutHintLabel_, 1);
    scoutCol->addLayout(scoutBar);

    auto *scoutRow = new QHBoxLayout;
    scoutRow->setSpacing(8);
    front0Canvas_ = new OrthogonalRoiCanvas(OrthogonalRoiCanvas::AxisKind::Front0DegYZ, scoutPage);
    side90Canvas_ = new OrthogonalRoiCanvas(OrthogonalRoiCanvas::AxisKind::Side90DegXZ, scoutPage);
    scoutRow->addWidget(front0Canvas_, 1);
    scoutRow->addWidget(side90Canvas_, 1);
    scoutCol->addLayout(scoutRow, 1);
    viewTabs_->addTab(scoutPage, ct::i18n::tr("Orthogonal Projection ROI (0°+180° / 90°+270°)"));

    // Axis invariant: front0Canvas_ ALWAYS edits Y-Z (yMin..yMax) and side90Canvas_ ALWAYS edits X-Z (xMin..xMax).
    // Backends MUST place +Y projections in front0Deg/back180Deg and +X projections in side90Deg/side270Deg
    // (note LEAP CONE/FAN applies a -90 deg angle offset internally; see buildCbctOrthogonalScouts).
    connect(front0Canvas_, &OrthogonalRoiCanvas::roiEdited, this,
            [this](double y0, double y1, double z0, double z1) {
                syncingUi_ = true;
                yMinSpin_->setValue(y0);
                yMaxSpin_->setValue(y1);
                zMinSpin_->setValue(z0);
                zMaxSpin_->setValue(z1);
                previewZSlider_->setRange(static_cast<int>(std::floor(z0 * 10.0)),
                                          static_cast<int>(std::ceil(z1 * 10.0)));
                syncingUi_ = false;
                side90Canvas_->setRoiMm(xMinSpin_->value(), xMaxSpin_->value(), z0, z1);
                refreshScheduleSummary();
            });
    connect(side90Canvas_, &OrthogonalRoiCanvas::roiEdited, this,
            [this](double x0, double x1, double z0, double z1) {
                syncingUi_ = true;
                xMinSpin_->setValue(x0);
                xMaxSpin_->setValue(x1);
                zMinSpin_->setValue(z0);
                zMaxSpin_->setValue(z1);
                previewZSlider_->setRange(static_cast<int>(std::floor(z0 * 10.0)),
                                          static_cast<int>(std::ceil(z1 * 10.0)));
                syncingUi_ = false;
                front0Canvas_->setRoiMm(yMinSpin_->value(), yMaxSpin_->value(), z0, z1);
                refreshScheduleSummary();
            });
    connect(front0Canvas_, &OrthogonalRoiCanvas::previewZSelected, this, &HelicalReconStudioDialog::syncPreviewZUi);
    connect(side90Canvas_, &OrthogonalRoiCanvas::previewZSelected, this, &HelicalReconStudioDialog::syncPreviewZUi);

    // View Tab 1: Single-Slice Preview reusing CTStudio's GPU ImageCanvas
    auto *slicePage = new QWidget(viewTabs_);
    auto *sliceCol = new QVBoxLayout(slicePage);
    sliceCol->setContentsMargins(6, 6, 6, 6);
    sliceCol->setSpacing(6);

    auto *sliceBar = new QHBoxLayout;
    sliceBar->setSpacing(6);
    auto *fitBtn = new QPushButton(ct::i18n::tr("Fit Window"), slicePage);
    fitBtn->setAutoDefault(false);
    IconManager::instance().bind(fitBtn, QStringLiteral("resize_image"), 16);
    auto *origBtn = new QPushButton(ct::i18n::tr("Original Scale"), slicePage);
    origBtn->setAutoDefault(false);
    IconManager::instance().bind(origBtn, QStringLiteral("full_screen_maximize"), 16);
    auto *autoWlBtn = new QPushButton(ct::i18n::tr("Auto W/L"), slicePage);
    autoWlBtn->setAutoDefault(false);
    IconManager::instance().bind(autoWlBtn, QStringLiteral("brightness_high"), 16);
    sliceInfoLabel_ = new QLabel(ct::i18n::tr("No slice preview yet"), slicePage);
    sliceInfoLabel_->setObjectName(QStringLiteral("PanelNote"));
    sliceInfoLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    sliceBar->addWidget(fitBtn);
    sliceBar->addWidget(origBtn);
    sliceBar->addWidget(autoWlBtn);
    sliceBar->addWidget(sliceInfoLabel_, 1);
    sliceCol->addLayout(sliceBar);

    sliceCanvas_ = new ImageCanvas(slicePage);
    sliceCanvas_->setMinimumSize(180, 140);
    sliceCol->addWidget(sliceCanvas_, 1);
    viewTabs_->addTab(slicePage, ct::i18n::tr("Single-Slice Preview"));

    // View Tab 2: Automated Multi-Scan Batch Queue (ReconStudioBatchQueue.cpp)
    buildBatchQueueTab();

    connect(fitBtn, &QPushButton::clicked, this, [this]() { if (sliceCanvas_) sliceCanvas_->fitToWindow(); });
    connect(origBtn, &QPushButton::clicked, this, [this]() { if (sliceCanvas_) sliceCanvas_->actualSize(); });
    connect(autoWlBtn, &QPushButton::clicked, this, [this]() { if (sliceCanvas_) sliceCanvas_->autoWindowLevel(); });

    // Collapsible COR strip panel inside vertical splitter
    corStripPanel_ = new QWidget(this);
    auto *corCol = new QVBoxLayout(corStripPanel_);
    corCol->setContentsMargins(0, 2, 0, 0);
    corCol->setSpacing(4);

    auto *corHeaderRow = new QHBoxLayout;
    corHeaderRow->setContentsMargins(2, 0, 2, 0);
    corHeaderRow->setSpacing(8);
    auto *corStripHeader = new QLabel(ct::i18n::tr("COR Candidate Visual Strip"), corStripPanel_);
    corStripHeader->setObjectName(QStringLiteral("PanelSubtitle"));
    corStripHeader->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    corStripHeader->setToolTip(
        ct::i18n::tr("COR Candidate Visual Strip (click any tile or press Left/Right to zoom-compare in preview above)"));

    toggleCorStripBtn_ = new QPushButton(ct::i18n::tr("Collapse COR Strip"), corStripPanel_);
    toggleCorStripBtn_->setAutoDefault(false);
    connect(toggleCorStripBtn_, &QPushButton::clicked, this, [this]() {
        setCorStripExpanded(!corStripExpanded_);
    });

    corHeaderRow->addWidget(corStripHeader, 1);
    corHeaderRow->addWidget(toggleCorStripBtn_);
    corCol->addLayout(corHeaderRow);

    corStrip_ = new CorCandidateStripWidget(corStripPanel_);
    corCol->addWidget(corStrip_, 1);
    connect(corStrip_, &CorCandidateStripWidget::candidateSelected, this, [this](int idx, double corPx) {
        corSpin_->setValue(corPx);
        showCorCandidateInCanvas(idx, /*preserveZoom=*/true);
        corResultLabel_->setText(
            ct::i18n::tr("Inspecting COR = %1 px (zoom/pan preserved across tiles; click 'Preview Slice' for 1x full res)")
                .arg(corPx, 0, 'f', 2));
    });

    progressBar_ = new QProgressBar(this);
    telemetryLabel_ = new QLabel(ct::i18n::tr("Ready · Select a projection folder to start"), this);
    telemetryLabel_->setObjectName(QStringLiteral("PanelNote"));

    loadBtn_ = new QPushButton(ct::i18n::tr("Load / Build Scouts"), this);
    loadBtn_->setObjectName(QStringLiteral("HelicalLoadBtn"));
    loadBtn_->setAutoDefault(false);
    IconManager::instance().bind(loadBtn_, QStringLiteral("folder_open"), 16);

    autoCorBtn_ = new QPushButton(ct::i18n::tr("One-Click COR"), this);
    autoCorBtn_->setAutoDefault(false);
    IconManager::instance().bind(autoCorBtn_, QStringLiteral("my_location"), 16);

    previewBtn_ = new QPushButton(ct::i18n::tr("Preview Slice"), this);
    previewBtn_->setAutoDefault(false);
    IconManager::instance().bind(previewBtn_, QStringLiteral("eye"), 16);

    openMainBtn_ = new QPushButton(ct::i18n::tr("Open in Main Window"), this);
    openMainBtn_->setAutoDefault(false);
    IconManager::instance().bind(openMainBtn_, QStringLiteral("open"), 16);
    openMainBtn_->setEnabled(false);

    exportBtn_ = new QPushButton(ct::i18n::tr("Export 16-bit Volume"), this);
    exportBtn_->setObjectName(QStringLiteral("PrimaryButton"));
    exportBtn_->setAutoDefault(false);
    IconManager::instance().bind(exportBtn_, QStringLiteral("play"), 16);

    stopBtn_ = new QPushButton(ct::i18n::tr("Stop"), this);
    stopBtn_->setAutoDefault(false);
    ui::styleStopButton(stopBtn_);
    IconManager::instance().bind(stopBtn_, QStringLiteral("dismiss"), 16);
    stopBtn_->setEnabled(false);

    connect(loadBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onLoadAndBuildScouts);
    connect(autoCorBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onRunAutoCor);
    connect(previewBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onPreviewSingleSlice);
    connect(openMainBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onOpenSliceInMainWindow);
    connect(exportBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onStartBatchExport);
    connect(stopBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onCancelActiveWork);
}

void HelicalReconStudioDialog::setCorStripExpanded(bool expanded) {
    corStripExpanded_ = expanded;
    if (corStrip_) corStrip_->setVisible(expanded);
    if (corStripPanel_) {
        corStripPanel_->setMaximumHeight(expanded ? QWIDGETSIZE_MAX : 34);
    }
    if (toggleCorStripBtn_) {
        toggleCorStripBtn_->setText(expanded ? ct::i18n::tr("Collapse COR Strip")
                                             : ct::i18n::tr("Expand COR Strip"));
    }
}

void HelicalReconStudioDialog::setBusyState(bool busy, const QString &badgeText) {
    busy_ = busy;
    const bool hasData = isLoadedInputMatchingCurrentDir();
    const bool directAcq = centerPolicyCombo_ &&
                           static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt()) ==
                               recon::ReconCenterPolicy::AcquisitionGeometryDirect;
    loadBtn_->setEnabled(!busy);
    autoCorBtn_->setEnabled(!busy && hasData && !directAcq);
    previewBtn_->setEnabled(!busy && hasData);
    exportBtn_->setEnabled(!busy && hasData);
    openMainBtn_->setEnabled(!busy && hasData && lastSlice_.ok && hooks_.openInMainWindow);
    stopBtn_->setEnabled(busy);
    paramTabs_->setEnabled(!busy);
    if (modalityCombo_) modalityCombo_->setEnabled(!busy && !(hasData && scanInfo_.isSessionV1Archive));
    if (backendCombo_) backendCombo_->setEnabled(!busy);
    if (!busy) updateV1ArchiveFieldLocks();
    updateBatchQueueControls();

    ui::setTextIfChanged(statusBadge_, badgeText);
    ui::setPropertyIfChanged(statusLed_, "status", busy ? QStringLiteral("demo") : QStringLiteral("ready"));
}

void HelicalReconStudioDialog::updateStatusTelemetry(const recon::ReconProgress &prog) {
    if (prog.totalSlices > 0) {
        const int pct = std::clamp(static_cast<int>(std::llround(100.0 * prog.completedSlices / prog.totalSlices)), 0, 100);
        progressBar_->setRange(0, 100);
        progressBar_->setValue(pct);
        if (hooks_.updateTask && activeShellTaskId_ > 0) {
            hooks_.updateTask(activeShellTaskId_, pct, prog.stageText);
        }
    } else if (prog.slabViews > 0) {
        const int pct = std::clamp(static_cast<int>(std::llround(100.0 * prog.currentView / prog.slabViews)), 0, 100);
        progressBar_->setRange(0, 100);
        progressBar_->setValue(pct);
    }
    QStringList parts;
    if (!prog.stageText.isEmpty()) parts << prog.stageText;
    if (prog.msPerView > 0.01) parts << QStringLiteral("%1 ms/view").arg(prog.msPerView, 0, 'f', 1);
    if (prog.etaSec > 0.5) parts << ct::i18n::tr("ETA %1 min").arg(prog.etaSec / 60.0, 0, 'f', 1);
    if (prog.liveFreeVramBytes > 0) {
        parts << QStringLiteral("VRAM free %1 GB")
                     .arg(static_cast<double>(prog.liveFreeVramBytes) / (1024.0 * 1024.0 * 1024.0), 0, 'f', 1);
    }
    telemetryLabel_->setText(parts.join(QStringLiteral("   ·   ")));
}

void HelicalReconStudioDialog::updateSliceOverlayRoi() {
    // Orthogonal canvases enforce physical X/Y/Z bounds; single-slice preview reconstructs exact ROI.
}

void HelicalReconStudioDialog::stopAndCleanup() {
    if (cancelFlag_) cancelFlag_->store(true);
    if (hooks_.finishTask && activeShellTaskId_ > 0) {
        hooks_.finishTask(activeShellTaskId_);
        activeShellTaskId_ = 0;
    }
    helical::clearHelicalProjectionCache();
}

void HelicalReconStudioDialog::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    applyResponsiveLayout(width());
}

void HelicalReconStudioDialog::applyResponsiveLayout(int currentWidth) {
    const bool compact = (currentWidth > 0 && currentWidth < 920);
    if (compact == compactLayout_) return;
    compactLayout_ = compact;
    if (paramTabs_) {
        paramTabs_->setMinimumHeight(compact ? 140 : 0);
    }
    if (mainSplitter_) {
        mainSplitter_->setOrientation(compact ? Qt::Vertical : Qt::Horizontal);
        auto applySplitSizes = [this, compact, currentWidth]() {
            if (!mainSplitter_) return;
            if (compact) {
                const int availH = std::max(360, mainSplitter_->height() > 120 ? mainSplitter_->height() : (height() - 180));
                const int topH = std::max(145, availH * 34 / 100);
                const int botH = std::max(240, availH - topH);
                mainSplitter_->setSizes({topH, botH});
                if (rightSplitter_ && corStripExpanded_) {
                    const int corH = std::clamp(botH * 32 / 100, 108, 130);
                    rightSplitter_->setSizes({std::max(170, botH - corH), corH});
                }
            } else {
                mainSplitter_->setSizes({470, std::max(450, currentWidth - 490)});
                if (rightSplitter_ && corStripExpanded_) {
                    rightSplitter_->setSizes({560, 175});
                }
            }
        };
        applySplitSizes();
        QTimer::singleShot(0, this, applySplitSizes);
    }
    if (footerButtonsLayout_) {
        footerButtonsLayout_->setDirection(compact ? QBoxLayout::TopToBottom : QBoxLayout::LeftToRight);
    }
    if (scoutHintLabel_) {
        scoutHintLabel_->setVisible(!compact);
    }
    if (modalityNoticeLabel_) {
        modalityNoticeLabel_->setVisible(!compact);
    }
}

void HelicalReconStudioDialog::closeEvent(QCloseEvent *event) {
    if (busy_ && !confirmCloseHelicalReconStudio(this, this)) {
        if (event) event->ignore();
        return;
    }
    stopAndCleanup();
    QWidget::closeEvent(event);
}

void HelicalReconStudioDialog::onBrowseInputDir() {
    const QString init = inputDirEdit_->text().isEmpty() ? AppSettings::instance().lastImageDirectory() : inputDirEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Select Projection Directory"), init);
    if (!dir.isEmpty()) loadDirectory(dir);
}

void HelicalReconStudioDialog::onBrowseOutputDir() {
    const QString init = outputDirEdit_->text().isEmpty() ? AppSettings::instance().exportDirectory() : outputDirEdit_->text();
    const QString dir = QFileDialog::getExistingDirectory(this, ct::i18n::tr("Select Output Directory"), init);
    if (!dir.isEmpty()) outputDirEdit_->setText(dir);
}

void HelicalReconStudioDialog::onBrowseAirFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Select External Air / Flat-Field File"),
        inputDirEdit_->text(), ct::i18n::tr("Images / RVCT (*.tif *.tiff *.rvct *.raw *.*)"));
    if (!path.isEmpty()) airFileEdit_->setText(path);
}

bool HelicalReconStudioDialog::isLoadedInputMatchingCurrentDir() const {
    if (!scanInfo_.valid || !inputDirEdit_) return false;
    const QString cur = QDir::cleanPath(inputDirEdit_->text().trimmed());
    if (cur.isEmpty()) return false;
    return (!scanInputRootDir_.isEmpty() && QDir::cleanPath(scanInputRootDir_) == cur) ||
           QDir::cleanPath(scanInfo_.directory) == cur ||
           (scanInfo_.isSessionV1Archive && !scanInfo_.sessionV1RootDir.isEmpty() &&
            QDir::cleanPath(scanInfo_.sessionV1RootDir) == cur);
}

bool HelicalReconStudioDialog::hasSliceCanvasImageInUi() const {
    return sliceCanvas_ && sliceCanvas_->hasImage();
}

void HelicalReconStudioDialog::clearPreviewAndCorState() {
    lastCorCandidates_.clear();
    lastSlice_ = recon::ReconSliceResult{};
    if (sliceCanvas_) sliceCanvas_->clear();
    if (corStrip_) corStrip_->clearCandidates();
    if (sliceInfoLabel_) sliceInfoLabel_->setText(ct::i18n::tr("No slice preview yet"));
    if (openMainBtn_) openMainBtn_->setEnabled(false);
}

void HelicalReconStudioDialog::clearLoadedDatasetState(const QString &reasonSummary) {
    scanInfo_ = recon::ReconDatasetInfo{};
    baseGeometry_ = recon::ReconGeometry{};
    scanInputRootDir_.clear();
    darkFlatCache_.clear();
    lastScouts_ = recon::OrthogonalScoutResult{};
    if (front0Canvas_) front0Canvas_->clearScout();
    if (side90Canvas_) side90Canvas_->clearScout();
    clearPreviewAndCorState();
    if (datasetSummaryLabel_) {
        datasetSummaryLabel_->setText(reasonSummary.isEmpty() ? ct::i18n::tr("No dataset loaded") : reasonSummary);
    }
    if (airSummaryLabel_) airSummaryLabel_->setText(ct::i18n::tr("Not estimated yet"));
    updateV1ArchiveFieldLocks();
    updateCenterPolicyUi();
}

void HelicalReconStudioDialog::onOpenSliceInMainWindow() {
    if (!lastSlice_.ok || !hooks_.openInMainWindow) return;
    const QString tmpDir = QStandardPaths::writableLocation(QStandardPaths::TempLocation);
    const QString path = QDir(tmpDir).filePath(
        QStringLiteral("ctstudio_recon_z%1_cor%2.tiff")
            .arg(lastSlice_.zMm, 0, 'f', 2)
            .arg(lastSlice_.uCorPx, 0, 'f', 2));
    QString err;
    if (helical::saveSliceTiffFloat32(path, lastSlice_.pixels.data(), lastSlice_.width, lastSlice_.height,
                                      voxelSizeSpin_->value(), &err)) {
        lastPreviewTempPath_ = path;
        hooks_.openInMainWindow(path);
    } else {
        telemetryLabel_->setText(err);
    }
}

void HelicalReconStudioDialog::onCancelActiveWork() {
    if (cancelFlag_) cancelFlag_->store(true);
    telemetryLabel_->setText(ct::i18n::tr("Stopping active reconstruction job..."));
}

} // namespace ct::detail

namespace ct {

QWidget *createHelicalReconStudioWidget(QWidget *parent, BatchTaskHooks hooks) {
    auto *studio = new detail::HelicalReconStudioDialog(parent);
    if (hooks.beginTask || hooks.openInMainWindow) {
        studio->setTaskHooks(std::move(hooks));
    }
    return studio;
}

QWidget *findHelicalReconStudio(QWidget *parent) {
    if (parent) {
        if (auto *found = parent->findChild<QWidget *>(QStringLiteral("HelicalReconStudio"))) {
            return found;
        }
    }
    for (QWidget *top : QApplication::topLevelWidgets()) {
        if (!top) continue;
        if (top->objectName() == QStringLiteral("HelicalReconStudio")) return top;
        if (auto *found = top->findChild<QWidget *>(QStringLiteral("HelicalReconStudio"))) {
            return found;
        }
    }
    return nullptr;
}

bool isHelicalReconStudioBusy(const QWidget *studioWidget) {
    const auto *studio = dynamic_cast<const detail::HelicalReconStudioDialog *>(studioWidget);
    return studio && studio->isBusy();
}

bool confirmCloseHelicalReconStudio(QWidget *studioWidget, QWidget *dialogParent) {
    auto *studio = dynamic_cast<detail::HelicalReconStudioDialog *>(studioWidget);
    if (!studio || !studio->isBusy()) return true;
    const auto btn = QMessageBox::question(
        dialogParent ? dialogParent : studio,
        ct::i18n::tr("Reconstruction Running"),
        ct::i18n::tr("A CT reconstruction task is currently running. Stop and close the studio?"),
        QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
    return btn == QMessageBox::Yes;
}

void stopHelicalReconStudioActiveWork(QWidget *studioWidget) {
    if (auto *studio = dynamic_cast<detail::HelicalReconStudioDialog *>(studioWidget)) {
        studio->stopAndCleanup();
    }
}

void showHelicalReconStudio(QWidget *parent, BatchTaskHooks hooks) {
    auto *studio = dynamic_cast<detail::HelicalReconStudioDialog *>(findHelicalReconStudio(parent));
    if (!studio) {
        studio = new detail::HelicalReconStudioDialog(parent);
        studio->setWindowFlags(Qt::Window | Qt::WindowMinMaxButtonsHint | Qt::WindowCloseButtonHint);
        studio->resize(1400, 860);
        if (!parent) studio->setAttribute(Qt::WA_DeleteOnClose, true);
    }
    if (hooks.beginTask || hooks.openInMainWindow) {
        studio->setTaskHooks(std::move(hooks));
    }
    studio->show();
    studio->raise();
    studio->activateWindow();
}

} // namespace ct
