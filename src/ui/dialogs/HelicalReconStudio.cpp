#include "ui/dialogs/HelicalReconStudio.h"
#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/recon/ReconScheduler.h"
#include "ui/components/ImageCanvas.h"
#include "ui/components/ProjectionDiagram.h"
#include "ui/theme/ThemeManager.h"
#include "ui/components/UiPrimitives.h"
#include "ui/dialogs/DeviceCenterHelpers.h"
#include "ui/theme/IconManager.h"

#include <QCloseEvent>
#include <QHBoxLayout>
#include <QSplitter>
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

HelicalReconStudioDialog::HelicalReconStudioDialog(QWidget *parent) : QDialog(parent) {
    setObjectName(QStringLiteral("HelicalReconStudio"));
    setWindowTitle(ct::i18n::tr("CT Reconstruction Studio (CBCT / Helical)"));
    setWindowFlags(windowFlags() | Qt::WindowMinMaxButtonsHint);
    resize(1400, 860);
    setMinimumSize(960, 620);

    hwCaps_ = recon::probeUnifiedHardwareCaps();

    auto *root = new QVBoxLayout(this);
    root->setContentsMargins(10, 8, 10, 10);
    root->setSpacing(8);

    const auto m=theme::metrics();
    auto *headRow=new QHBoxLayout;
    headRow->setSpacing(m.groupGap);
    headRow->addWidget(ui::buildPanelHeader(ct::i18n::tr("CT Reconstruction"),{},
                                              &statusLed_,&statusBadge_,this));
    headRow->addWidget(buildModalityBar(),1);
    root->addLayout(headRow);
    root->addWidget(ui::createDividerLine(this));
    buildParameterTabs();
    buildWorkspaceAndFooter();

    auto *input=new QHBoxLayout;
    input->setSpacing(m.formGap);
    auto *source=new QLabel(ct::i18n::tr("Projection Dir"),this);
    source->setBuddy(inputDirEdit_);
    browseInput_=new QPushButton(ct::i18n::tr("Browse"),this);
    browseInput_->setAutoDefault(false);
    IconManager::instance().bind(browseInput_,QStringLiteral("folder_open"),m.groupGap);
    connect(browseInput_,&QPushButton::clicked,this,&HelicalReconStudioDialog::onBrowseInputDir);
    connect(inputDirEdit_,&QLineEdit::returnPressed,loadBtn_,&QPushButton::click);
    input->addWidget(source);
    input->addWidget(inputDirEdit_,1);
    input->addWidget(browseInput_);
    input->addWidget(loadBtn_);
    root->addLayout(input);

    // Free horizontal splitter (NO max width lock on left paramTabs_!)
    auto *hSplitter = new QSplitter(Qt::Horizontal, this);
    hSplitter->setObjectName(QStringLiteral("HelicalMainSplitter"));
    hSplitter->setChildrenCollapsible(false);
    hSplitter->setHandleWidth(6);
    hSplitter->addWidget(paramTabs_);

    // Free vertical splitter on right between preview viewports and collapsible COR strip
    auto *vSplitter = new QSplitter(Qt::Vertical, hSplitter);
    vSplitter->setObjectName(QStringLiteral("HelicalRightSplitter"));
    vSplitter->setChildrenCollapsible(false);
    vSplitter->setHandleWidth(6);
    vSplitter->addWidget(viewTabs_);
    vSplitter->addWidget(corStripPanel_);
    vSplitter->setStretchFactor(0, 4);
    vSplitter->setStretchFactor(1, 1);
    vSplitter->setSizes({560, 175});

    hSplitter->addWidget(vSplitter);
    hSplitter->setStretchFactor(0, 0);
    hSplitter->setStretchFactor(1, 1);
    const int inspector=std::max(m.controlHeight*13,paramTabs_->minimumWidth());
    hSplitter->setSizes({inspector,width()-inspector});

    root->addWidget(hSplitter, 1);
    root->addWidget(ui::createDividerLine(this));

    auto *progRow = new QHBoxLayout;
    progRow->setSpacing(10);
    progressBar_->setRange(0, 100);
    progressBar_->setValue(0);
    progressBar_->setTextVisible(true);
    progressBar_->setMinimumWidth(200);
    progressBar_->setMaximumWidth(340);
    telemetryLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    progRow->addWidget(progressBar_);
    progRow->addWidget(telemetryLabel_, 1);
    root->addLayout(progRow);

    auto *btnRow = new QHBoxLayout;
    btnRow->setSpacing(6);
    btnRow->addWidget(autoCorBtn_);
    btnRow->addWidget(previewBtn_);
    btnRow->addWidget(openMainBtn_);
    btnRow->addStretch(1);
    btnRow->addWidget(exportBtn_);
    btnRow->addWidget(stopBtn_);
    root->addLayout(btnRow);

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
    viewTabs_->setMinimumHeight(240);

    // View Tab 0: VG-style side-by-side 4-angle dual-overlay ROI canvases (0°+180° Y-Z and 90°+270° X-Z)
    auto *scoutHost = new QWidget(viewTabs_);
    auto *hostLayout = new QVBoxLayout(scoutHost);
    hostLayout->setContentsMargins(0,0,0,0);
    emptyScouts_=new ui::ProjectionDiagram(ui::ProjectionDiagram::View::Reconstruction,scoutHost);
    hostLayout->addWidget(emptyScouts_);
    auto *scoutPage = new QWidget(scoutHost);
    scoutControls_=scoutPage;
    hostLayout->addWidget(scoutPage);
    auto *scoutCol = new QVBoxLayout(scoutPage);
    scoutCol->setContentsMargins(6, 6, 6, 6);
    scoutCol->setSpacing(6);

    auto *scoutBar = new QHBoxLayout;
    scoutBar->setSpacing(8);
    auto *modeLbl = new QLabel(ct::i18n::tr("Overlay Mode"), scoutPage);
    modeLbl->setObjectName(QStringLiteral("PanelField"));
    scoutOverlayCombo_ = new QComboBox(scoutPage);
    scoutOverlayCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    scoutOverlayCombo_->setMinimumContentsLength(12);
    scoutOverlayCombo_->setSizePolicy(QSizePolicy::Expanding,QSizePolicy::Fixed);
    scoutOverlayCombo_->setObjectName(QStringLiteral("HelicalScoutOverlayCombo"));
    const auto addMode = [this](const QString &label, const QString &hint, OrthogonalRoiCanvas::OverlayMode mode) {
        scoutOverlayCombo_->addItem(label, static_cast<int>(mode));
        scoutOverlayCombo_->setItemData(scoutOverlayCombo_->count()-1, hint, Qt::ToolTipRole);
    };
    addMode(ct::i18n::tr("Max envelope"), ct::i18n::tr("Max Envelope (0°+180° / 90°+270° Recommended)"),
            OrthogonalRoiCanvas::OverlayMode::MaxEnvelope);
    addMode(ct::i18n::tr("Dual color"), ct::i18n::tr("Dual Color (Cyan 0°/90° + Amber 180°/270°)"),
            OrthogonalRoiCanvas::OverlayMode::DualColor);
    addMode(ct::i18n::tr("Primary angles"), ct::i18n::tr("Primary Angles Only (0° / 90°)"),
            OrthogonalRoiCanvas::OverlayMode::PrimaryOnly);
    addMode(ct::i18n::tr("Opposite angles"), ct::i18n::tr("Mirrored Opposite Only (180° / 270°)"),
            OrthogonalRoiCanvas::OverlayMode::OppositeOnly);
    const auto refreshHint = [this] {
        scoutOverlayCombo_->setToolTip(scoutOverlayCombo_->currentData(Qt::ToolTipRole).toString());
    };
    refreshHint();
    connect(scoutOverlayCombo_, &QComboBox::currentIndexChanged, this, refreshHint);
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

    auto *scoutHint = new QLabel(
        ct::i18n::tr("Blue=PI-valid Z · Frame outer silhouette"),
        scoutPage);
    scoutHint->setObjectName(QStringLiteral("PanelNote"));
    scoutHint->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);
    scoutHint->setToolTip(
        ct::i18n::tr("Frame outer silhouette of 0°+180° & 90°+270° overlays to prevent cone-beam clipping. Blue lines = PI-valid Z; amber line = Preview Z."));

    scoutBar->addWidget(modeLbl);
    scoutBar->addWidget(scoutOverlayCombo_,3);
    scoutBar->addWidget(expandRoiBtn);

    scoutCol->addLayout(scoutBar);
    scoutCol->addWidget(scoutHint);

    auto *scoutRow = new QHBoxLayout;
    scoutRow->setSpacing(8);
    front0Canvas_ = new OrthogonalRoiCanvas(OrthogonalRoiCanvas::AxisKind::Front0DegYZ, scoutPage);
    side90Canvas_ = new OrthogonalRoiCanvas(OrthogonalRoiCanvas::AxisKind::Side90DegXZ, scoutPage);
    scoutRow->addWidget(front0Canvas_, 1);
    scoutRow->addWidget(side90Canvas_, 1);
    scoutCol->addLayout(scoutRow, 1);
    viewTabs_->addTab(scoutHost, ct::i18n::tr("Projection ROI"));
    viewTabs_->setTabToolTip(0,ct::i18n::tr("Orthogonal Projection ROI (0°+180° / 90°+270°)"));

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
    sliceCanvas_->setMinimumSize(280, 220);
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
    auto *corStripHeader = new QLabel(
        ct::i18n::tr("COR Candidate Visual Strip (click any tile or press Left/Right to zoom-compare in preview above)"),
        corStripPanel_);
    corStripHeader->setObjectName(QStringLiteral("PanelSubtitle"));
    corStripHeader->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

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

    loadBtn_ = new QPushButton(ct::i18n::tr("Load projections"), this);
    loadBtn_->setToolTip(ct::i18n::tr("Load / Build Scouts"));
    loadBtn_->setObjectName(QStringLiteral("HelicalLoadBtn"));
    loadBtn_->setAutoDefault(false);
    IconManager::instance().bind(loadBtn_, QStringLiteral("open"), 16);

    autoCorBtn_ = new QPushButton(ct::i18n::tr("One-Click COR"), this);
    autoCorBtn_->setAutoDefault(false);
    IconManager::instance().bind(autoCorBtn_, QStringLiteral("my_location"), 16);

    previewBtn_ = new QPushButton(ct::i18n::tr("Preview Slice"), this);
    previewBtn_->setObjectName(QStringLiteral("HelicalPreviewBtn"));
    previewBtn_->setAutoDefault(false);
    IconManager::instance().bind(previewBtn_, QStringLiteral("eye"), 16);

    openMainBtn_ = new QPushButton(ct::i18n::tr("Open in Main Window"), this);
    openMainBtn_->setAutoDefault(false);
    IconManager::instance().bind(openMainBtn_, QStringLiteral("open"), 16);
    openMainBtn_->setEnabled(false);

    exportBtn_ = new QPushButton(ct::i18n::tr("Export 16-bit Volume"), this);
    exportBtn_->setProperty("variant","primary");
    exportBtn_->setAutoDefault(false);
    IconManager::instance().bind(exportBtn_, QStringLiteral("play"), 16);

    stopBtn_ = new QPushButton(ct::i18n::tr("Stop"), this);
    stopBtn_->setObjectName(QStringLiteral("HelicalStopBtn"));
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
    const bool hasData = scanInfo_.valid;
    loadBtn_->setEnabled(!busy);
    browseInput_->setEnabled(!busy);
    inputDirEdit_->setEnabled(!busy);
    progressBar_->setVisible(busy);
    emptyScouts_->setVisible(!lastScouts_.ok);
    scoutControls_->setVisible(lastScouts_.ok);
    corStripPanel_->setVisible(hasData && !lastCorCandidates_.empty());
    ui::setPropertyIfChanged(loadBtn_,"variant",hasData?"secondary":"primary");
    autoCorBtn_->setEnabled(!busy && hasData);
    previewBtn_->setEnabled(!busy && hasData);
    exportBtn_->setEnabled(!busy && hasData);
    openMainBtn_->setEnabled(!busy && lastSlice_.ok && hooks_.openInMainWindow);
    stopBtn_->setEnabled(busy);
    paramTabs_->setEnabled(!busy);
    if (modalityCombo_) modalityCombo_->setEnabled(!busy);
    if (backendCombo_) backendCombo_->setEnabled(!busy);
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

void HelicalReconStudioDialog::closeEvent(QCloseEvent *event) {
    if (!ui::device_center::confirmCloseWhileBusy(
            this, busy_,
            ct::i18n::tr("Reconstruction Running"),
            ct::i18n::tr("A CT reconstruction task is currently running. Stop and close the studio?"),
            event)) {
        return;
    }
    if (cancelFlag_) cancelFlag_->store(true);
    if (hooks_.finishTask && activeShellTaskId_ > 0) {
        hooks_.finishTask(activeShellTaskId_);
        activeShellTaskId_ = 0;
    }
    helical::clearHelicalProjectionCache();
    QDialog::closeEvent(event);
}

} // namespace ct::detail

namespace ct {

QDialog *findHelicalReconStudio(QWidget *parent) {
    return parent ? parent->findChild<QDialog *>(QStringLiteral("HelicalReconStudio")) : nullptr;
}

void showHelicalReconStudio(QWidget *parent, BatchTaskHooks hooks) {
    auto *studio = dynamic_cast<detail::HelicalReconStudioDialog *>(findHelicalReconStudio(parent));
    if (!studio) {
        studio = new detail::HelicalReconStudioDialog(parent);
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
