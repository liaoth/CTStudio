#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/helical/HelicalScheduler.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>

namespace ct::detail {
namespace {

QDoubleSpinBox *makeDblSpin(double lo, double hi, double val, int decimals, double step, const QString &suffix = {}) {
    auto *sp = new QDoubleSpinBox;
    sp->setRange(lo, hi);
    sp->setDecimals(decimals);
    sp->setSingleStep(step);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(58);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QSpinBox *makeIntSpin(int lo, int hi, int val, const QString &suffix = {}) {
    auto *sp = new QSpinBox;
    sp->setRange(lo, hi);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(58);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QComboBox *makeSafeCombo() {
    auto *cb = new QComboBox;
    cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cb->setMinimumContentsLength(8);
    cb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return cb;
}

QLabel *makeNoteLabel(const QString &text = {}) {
    auto *lbl = new QLabel(text);
    lbl->setObjectName(QStringLiteral("PanelNote"));
    lbl->setWordWrap(true);
    lbl->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Minimum);
    lbl->setMinimumHeight(20);
    lbl->setContentsMargins(0, 2, 0, 2);
    return lbl;
}

QFormLayout *addScrollFormTab(QTabWidget *tabs, const QString &title) {
    auto *body = new QWidget;
    auto *form = new QFormLayout(body);
    form->setContentsMargins(10, 8, 12, 10);
    form->setVerticalSpacing(7);
    form->setHorizontalSpacing(10);
    form->setRowWrapPolicy(QFormLayout::DontWrapRows);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    auto *scroll = ui::wrapScrollableBody(body, tabs);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    tabs->addTab(scroll, title);
    return form;
}

} // namespace

void HelicalReconStudioDialog::buildParameterTabs() {
    paramTabs_ = new QTabWidget(this);
    paramTabs_->setObjectName(QStringLiteral("HelicalParamTabs"));
    paramTabs_->setMinimumWidth(280);
    paramTabs_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);

    // -------------------------------------------------------------------------
    // Tab 1: Data & Geometry (all parameters manually editable)
    // -------------------------------------------------------------------------
    QFormLayout *fGeom = addScrollFormTab(paramTabs_, ct::i18n::tr("Geometry"));

    inputDirEdit_ = new QLineEdit;
    inputDirEdit_->setObjectName(QStringLiteral("HelicalInputDirEdit"));
    inputDirEdit_->setPlaceholderText(ct::i18n::tr("Select projection folder (.rvct / .tif / raw)..."));
    auto *browseInBtn = new QPushButton(ct::i18n::tr("Browse"));
    browseInBtn->setAutoDefault(false);
    IconManager::instance().bind(browseInBtn, QStringLiteral("folder_open"), 16);
    connect(browseInBtn, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseInputDir);
    auto *inRow = new QHBoxLayout;
    inRow->setContentsMargins(0, 0, 0, 0);
    inRow->setSpacing(4);
    inRow->addWidget(inputDirEdit_, 1);
    inRow->addWidget(browseInBtn);
    fGeom->addRow(ct::i18n::tr("Projection Dir"), inRow);

    datasetSummaryLabel_ = makeNoteLabel(ct::i18n::tr("No dataset loaded"));
    fGeom->addRow(ct::i18n::tr("Detected Meta"), datasetSummaryLabel_);
    fGeom->addRow(ui::createDividerLine(paramTabs_));

    sodSpin_ = makeDblSpin(1.0, 5000.0, 237.9147, 4, 0.5, QStringLiteral(" mm"));
    sddSpin_ = makeDblSpin(2.0, 10000.0, 907.2879, 4, 0.5, QStringLiteral(" mm"));
    pixelSizeSpin_ = makeDblSpin(0.001, 10.0, 0.139, 5, 0.001, QStringLiteral(" mm"));
    voxelSizeSpin_ = makeDblSpin(0.0005, 10.0, 0.0364495, 7, 0.0005, QStringLiteral(" mm"));
    pitchSpin_ = makeDblSpin(0.1, 2000.0, 85.0, 3, 0.5, QStringLiteral(" mm/rev"));
    turnsSpin_ = makeDblSpin(0.5, 200.0, 5.0, 3, 0.5, QStringLiteral(" rev"));
    projsPerTurnSpin_ = makeIntSpin(16, 20000, 1440);
    totalFramesSpin_ = makeIntSpin(16, 200000, 7200);
    detRowsSpin_ = makeIntSpin(16, 16384, 3031, QStringLiteral(" px"));
    detColsSpin_ = makeIntSpin(16, 16384, 2023, QStringLiteral(" px"));

    auto *autoVoxBtn = new QPushButton(ct::i18n::tr("Auto"));
    autoVoxBtn->setAutoDefault(false);
    autoVoxBtn->setToolTip(ct::i18n::tr("Compute natural voxel size = pixelSize / (SDD / SOD)"));
    connect(autoVoxBtn, &QPushButton::clicked, this, [this]() {
        const double mag = sodSpin_->value() > 1e-6 ? (sddSpin_->value() / sodSpin_->value()) : 1.0;
        voxelSizeSpin_->setValue(pixelSizeSpin_->value() / std::max(1e-6, mag));
        refreshScheduleSummary();
    });
    auto *voxRow = new QHBoxLayout;
    voxRow->setContentsMargins(0, 0, 0, 0);
    voxRow->setSpacing(4);
    voxRow->addWidget(voxelSizeSpin_, 1);
    voxRow->addWidget(autoVoxBtn);

    rotDirCombo_ = makeSafeCombo();
    rotDirCombo_->addItem(ct::i18n::tr("Clockwise (CW)"), static_cast<int>(helical::RotationDirection::Clockwise));
    rotDirCombo_->addItem(ct::i18n::tr("Counter-Clockwise (CCW)"), static_cast<int>(helical::RotationDirection::CounterClockwise));

    helicalDirCombo_ = makeSafeCombo();
    helicalDirCombo_->addItem(ct::i18n::tr("Upward (+Z)"), static_cast<int>(helical::HelicalDirection::Upward));
    helicalDirCombo_->addItem(ct::i18n::tr("Downward (-Z)"), static_cast<int>(helical::HelicalDirection::Downward));

    vFlipCheck_ = new QCheckBox(ct::i18n::tr("Vertical Flip (Row 0 = +Z Top)"));
    vFlipCheck_->setChecked(true);

    rebinRowsSpin_ = makeIntSpin(128, 4096, 1024);
    tdSmoothSpin_ = makeDblSpin(0.001, 0.2, 0.015, 4, 0.005);
    rawHeaderBytesSpin_ = makeIntSpin(0, 65536, 256, QStringLiteral(" B"));
    rawBigEndianCheck_ = new QCheckBox(ct::i18n::tr("Raw Big-Endian"));

    fGeom->addRow(ct::i18n::tr("SOD"), sodSpin_);
    fGeom->addRow(ct::i18n::tr("SDD"), sddSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Pixel Size"), pixelSizeSpin_);
    fGeom->addRow(ct::i18n::tr("Voxel Size"), voxRow);
    fGeom->addRow(ct::i18n::tr("Helical Pitch"), pitchSpin_);
    fGeom->addRow(ct::i18n::tr("Turns"), turnsSpin_);
    fGeom->addRow(ct::i18n::tr("Projections / Turn"), projsPerTurnSpin_);
    fGeom->addRow(ct::i18n::tr("Total Frames"), totalFramesSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Rows (H)"), detRowsSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Cols (W)"), detColsSpin_);
    fGeom->addRow(ct::i18n::tr("Rotation Direction"), rotDirCombo_);
    fGeom->addRow(ct::i18n::tr("Helical Direction"), helicalDirCombo_);
    fGeom->addRow(vFlipCheck_);
    fGeom->addRow(ui::createDividerLine(paramTabs_));
    fGeom->addRow(ct::i18n::tr("Katsevich Rebin Rows"), rebinRowsSpin_);
    fGeom->addRow(ct::i18n::tr("Tam-Danielsson Smooth"), tdSmoothSpin_);
    fGeom->addRow(ct::i18n::tr("RAW Header Offset"), rawHeaderBytesSpin_);
    fGeom->addRow(rawBigEndianCheck_);

    // -------------------------------------------------------------------------
    // Tab 2: Air Normalization & COR Calibration
    // -------------------------------------------------------------------------
    QFormLayout *fCor = addScrollFormTab(paramTabs_, ct::i18n::tr("Air / COR"));

    corSpin_ = makeDblSpin(0.0, 16384.0, 1011.0, 2, 0.5, QStringLiteral(" px"));
    auto *corBox = new QVBoxLayout;
    corBox->setContentsMargins(0, 0, 0, 0);
    corBox->setSpacing(4);
    corBox->addWidget(corSpin_);

    auto *nudgeRow = new QHBoxLayout;
    nudgeRow->setContentsMargins(0, 0, 0, 0);
    nudgeRow->setSpacing(4);
    auto addNudge = [&](const QString &lbl, double delta) {
        auto *b = new QPushButton(lbl);
        b->setAutoDefault(false);
        b->setMinimumWidth(40);
        connect(b, &QPushButton::clicked, this, [this, delta]() {
            corSpin_->setValue(corSpin_->value() + delta);
            if (corStrip_) corStrip_->setSelectedCorPx(corSpin_->value());
        });
        nudgeRow->addWidget(b, 1);
    };
    addNudge(QStringLiteral("-1"), -1.0);
    addNudge(QStringLiteral("-0.5"), -0.5);
    addNudge(QStringLiteral("+0.5"), 0.5);
    addNudge(QStringLiteral("+1"), 1.0);
    corBox->addLayout(nudgeRow);
    fCor->addRow(ct::i18n::tr("Center of Rotation (u)"), corBox);

    corUseProjInitCheck_ = new QCheckBox(ct::i18n::tr("Use Projection Coarse Init (Stage 1)"));
    corUseProjInitCheck_->setChecked(true);
    corCoarseHalfSpin_ = makeDblSpin(2.0, 200.0, 28.0, 1, 2.0, QStringLiteral(" px"));
    corCoarseStepSpin_ = makeDblSpin(0.5, 20.0, 4.0, 1, 0.5, QStringLiteral(" px"));
    corFineHalfSpin_ = makeDblSpin(0.5, 20.0, 3.0, 1, 0.5, QStringLiteral(" px"));
    corFineStepSpin_ = makeDblSpin(0.1, 2.0, 0.5, 2, 0.25, QStringLiteral(" px"));
    corBinCombo_ = makeSafeCombo();
    corBinCombo_->addItem(ct::i18n::tr("2x Fast Sweep (Recommended)"), 2);
    corBinCombo_->addItem(ct::i18n::tr("1x Full-Resolution Sweep"), 1);

    corResultLabel_ = makeNoteLabel(ct::i18n::tr("Enter COR manually or run One-Click COR."));

    fCor->addRow(corUseProjInitCheck_);
    fCor->addRow(ct::i18n::tr("Coarse Half-Range"), corCoarseHalfSpin_);
    fCor->addRow(ct::i18n::tr("Coarse Step"), corCoarseStepSpin_);
    fCor->addRow(ct::i18n::tr("Fine Half-Range"), corFineHalfSpin_);
    fCor->addRow(ct::i18n::tr("Fine Step"), corFineStepSpin_);
    fCor->addRow(ct::i18n::tr("Sweep Resolution"), corBinCombo_);
    fCor->addRow(ct::i18n::tr("Calibration Status"), corResultLabel_);
    fCor->addRow(ui::createDividerLine(paramTabs_));

    airModeCombo_ = makeSafeCombo();
    airModeCombo_->addItem(ct::i18n::tr("Auto Pure-Air 2D Plane"), static_cast<int>(helical::AirFieldMode::AutoPureAirPlane));
    airModeCombo_->addItem(ct::i18n::tr("Custom Frame Range"), static_cast<int>(helical::AirFieldMode::CustomFrameRange));
    airModeCombo_->addItem(ct::i18n::tr("External Flat-Field File"), static_cast<int>(helical::AirFieldMode::ExternalFile));
    airModeCombo_->addItem(ct::i18n::tr("Fixed Scalar I0"), static_cast<int>(helical::AirFieldMode::FixedScalar));
    connect(airModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateAirModeControlStates);

    airStartSpin_ = makeIntSpin(0, 200000, 7195);
    airEndSpin_ = makeIntSpin(0, 200000, 7199);
    auto *airRangeRow = new QHBoxLayout;
    airRangeRow->setContentsMargins(0, 0, 0, 0);
    airRangeRow->addWidget(airStartSpin_);
    airRangeRow->addWidget(new QLabel(QStringLiteral("..")));
    airRangeRow->addWidget(airEndSpin_);

    airFileEdit_ = new QLineEdit;
    airBrowseBtn_ = new QPushButton(ct::i18n::tr("Browse"));
    airBrowseBtn_->setAutoDefault(false);
    connect(airBrowseBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseAirFile);
    auto *airFileRow = new QHBoxLayout;
    airFileRow->setContentsMargins(0, 0, 0, 0);
    airFileRow->addWidget(airFileEdit_, 1);
    airFileRow->addWidget(airBrowseBtn_);

    airFixedSpin_ = makeDblSpin(1.0, 1e8, 16000.0, 1, 500.0);
    airDriftCheck_ = new QCheckBox(ct::i18n::tr("Per-View Air Border Drift Correction"));
    airDriftCheck_->setChecked(true);
    airBorderSpin_ = makeIntSpin(4, 256, 40, QStringLiteral(" px"));
    airSummaryLabel_ = makeNoteLabel(ct::i18n::tr("Not estimated yet"));

    fCor->addRow(ct::i18n::tr("Air Field Mode"), airModeCombo_);
    fCor->addRow(ct::i18n::tr("Air Frame Range"), airRangeRow);
    fCor->addRow(ct::i18n::tr("External Air File"), airFileRow);
    fCor->addRow(ct::i18n::tr("Fixed I0"), airFixedSpin_);
    fCor->addRow(airDriftCheck_);
    fCor->addRow(ct::i18n::tr("Border Width"), airBorderSpin_);
    fCor->addRow(ct::i18n::tr("Air Status"), airSummaryLabel_);

    // -------------------------------------------------------------------------
    // Tab 3: VG ROI & Full-Volume Export
    // -------------------------------------------------------------------------
    QFormLayout *fRoi = addScrollFormTab(paramTabs_, ct::i18n::tr("ROI / Export"));

    xMinSpin_ = makeDblSpin(-500.0, 500.0, -34.0, 2, 1.0, QStringLiteral(" mm"));
    xMaxSpin_ = makeDblSpin(-500.0, 500.0, 34.0, 2, 1.0, QStringLiteral(" mm"));
    yMinSpin_ = makeDblSpin(-500.0, 500.0, -34.0, 2, 1.0, QStringLiteral(" mm"));
    yMaxSpin_ = makeDblSpin(-500.0, 500.0, 34.0, 2, 1.0, QStringLiteral(" mm"));
    zMinSpin_ = makeDblSpin(-2000.0, 2000.0, -188.3, 2, 2.0, QStringLiteral(" mm"));
    zMaxSpin_ = makeDblSpin(-2000.0, 2000.0, 189.6, 2, 2.0, QStringLiteral(" mm"));

    for (auto *sp : {xMinSpin_, xMaxSpin_, yMinSpin_, yMaxSpin_, zMinSpin_, zMaxSpin_}) {
        sp->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Fixed);
        sp->setMinimumWidth(88);
    }
    auto makePairRow = [](QWidget *a, QWidget *b) {
        auto *r = new QHBoxLayout;
        r->setContentsMargins(0, 0, 0, 0);
        r->setSpacing(4);
        r->addWidget(a, 1);
        r->addWidget(new QLabel(QStringLiteral("..")));
        r->addWidget(b, 1);
        return r;
    };
    fRoi->addRow(ct::i18n::tr("X Range (90° Side)"), makePairRow(xMinSpin_, xMaxSpin_));
    fRoi->addRow(ct::i18n::tr("Y Range (0° Front)"), makePairRow(yMinSpin_, yMaxSpin_));
    fRoi->addRow(ct::i18n::tr("Z Range (Height)"), makePairRow(zMinSpin_, zMaxSpin_));

    auto *resetRoiBtn = new QPushButton(ct::i18n::tr("Fit Safe Full FOV"));
    resetRoiBtn->setAutoDefault(false);
    connect(resetRoiBtn, &QPushButton::clicked, this, [this]() {
        if (scanInfo_.valid) {
            applyRoiToUi(scanInfo_.suggestedRoi);
        }
    });
    volumeDimsLabel_ = makeNoteLabel(QStringLiteral("—"));
    fRoi->addRow(ct::i18n::tr("Output Volume"), volumeDimsLabel_);
    fRoi->addRow(resetRoiBtn);
    fRoi->addRow(ui::createDividerLine(paramTabs_));

    previewZSpin_ = makeDblSpin(-2000.0, 2000.0, 0.0, 2, 1.0, QStringLiteral(" mm"));
    previewZSlider_ = new QSlider(Qt::Horizontal);
    previewZSlider_->setRange(-2000, 2000);
    previewZSlider_->setValue(0);
    fRoi->addRow(ct::i18n::tr("Preview Slice Z"), previewZSpin_);
    fRoi->addRow(previewZSlider_);
    fRoi->addRow(ui::createDividerLine(paramTabs_));

    outputDirEdit_ = new QLineEdit;
    outputDirEdit_->setMinimumWidth(80);
    outputDirEdit_->setPlaceholderText(ct::i18n::tr("Select output directory for TIFF slices..."));
    auto *browseOutBtn = new QPushButton(ct::i18n::tr("Browse"));
    browseOutBtn->setAutoDefault(false);
    IconManager::instance().bind(browseOutBtn, QStringLiteral("folder_open"), 16);
    connect(browseOutBtn, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseOutputDir);
    auto *outRow = new QHBoxLayout;
    outRow->setContentsMargins(0, 0, 0, 0);
    outRow->setSpacing(4);
    outRow->addWidget(outputDirEdit_, 1);
    outRow->addWidget(browseOutBtn);

    filePrefixEdit_ = new QLineEdit(QStringLiteral("slice_"));
    bitDepthCombo_ = makeSafeCombo();
    bitDepthCombo_->addItem(ct::i18n::tr("16-bit Lossless TIFF (Recommended)"), static_cast<int>(helical::OutputBitDepth::UInt16));
    bitDepthCombo_->addItem(ct::i18n::tr("32-bit Float TIFF"), static_cast<int>(helical::OutputBitDepth::Float32));
    autoWindowCheck_ = new QCheckBox(ct::i18n::tr("Auto-Estimate Global 16-bit Window"));
    autoWindowCheck_->setChecked(true);
    floatMinSpin_ = makeDblSpin(-10.0, 10.0, 0.0, 5, 0.001);
    floatMaxSpin_ = makeDblSpin(-10.0, 10.0, 0.045, 5, 0.002);
    skipExistingCheck_ = new QCheckBox(ct::i18n::tr("Resume: Skip Already Exported Slabs"));
    skipExistingCheck_->setChecked(true);
    writeMetaCheck_ = new QCheckBox(ct::i18n::tr("Write recon_metadata.json"));
    writeMetaCheck_->setChecked(true);

    fRoi->addRow(ct::i18n::tr("Output Dir"), outRow);
    fRoi->addRow(ct::i18n::tr("Slice Prefix"), filePrefixEdit_);
    fRoi->addRow(ct::i18n::tr("Output Format"), bitDepthCombo_);
    fRoi->addRow(autoWindowCheck_);
    fRoi->addRow(ct::i18n::tr("Global Window Min"), floatMinSpin_);
    fRoi->addRow(ct::i18n::tr("Global Window Max"), floatMaxSpin_);
    fRoi->addRow(skipExistingCheck_);
    fRoi->addRow(writeMetaCheck_);

    connect(autoWindowCheck_, &QCheckBox::toggled, this, [this](bool on) {
        floatMinSpin_->setEnabled(!on);
        floatMaxSpin_->setEnabled(!on);
    });
    connect(bitDepthCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this](int) {
        if (!syncingUi_) refreshScheduleSummary();
    });
    floatMinSpin_->setEnabled(false);
    floatMaxSpin_->setEnabled(false);

    // -------------------------------------------------------------------------
    // Tab 4: Dynamic Hardware Scheduler
    // -------------------------------------------------------------------------
    QFormLayout *fHw = addScrollFormTab(paramTabs_, ct::i18n::tr("Hardware Schedule"));

    hwDetectedLabel_ = makeNoteLabel(QStringLiteral("—"));
    fHw->addRow(ct::i18n::tr("Detected Hardware"), hwDetectedLabel_);

    hwProfileCombo_ = makeSafeCombo();
    hwProfileCombo_->addItem(ct::i18n::tr("Auto Maximize (Dynamic VRAM / RAM / Multi-Thread)"),
                             static_cast<int>(helical::HardwareProfile::AutoMaximize));
    hwProfileCombo_->addItem(ct::i18n::tr("Balanced (Desktop Headroom)"),
                             static_cast<int>(helical::HardwareProfile::Balanced));
    hwProfileCombo_->addItem(ct::i18n::tr("Safe Low-VRAM"),
                             static_cast<int>(helical::HardwareProfile::SafeLowVram));
    hwProfileCombo_->addItem(ct::i18n::tr("CPU Only (Reference Fallback)"),
                             static_cast<int>(helical::HardwareProfile::CpuOnly));
    fHw->addRow(ct::i18n::tr("Scheduling Profile"), hwProfileCombo_);
    fHw->addRow(ui::createDividerLine(paramTabs_));

    overrideSlabCheck_ = new QCheckBox(ct::i18n::tr("Override Slab Slices (Nz)"));
    slabNzSpin_ = makeIntSpin(4, 4096, 128);
    slabNzSpin_->setEnabled(false);
    connect(overrideSlabCheck_, &QCheckBox::toggled, slabNzSpin_, &QWidget::setEnabled);

    overrideReaderCheck_ = new QCheckBox(ct::i18n::tr("Override I/O Reader Threads"));
    readerThreadsSpin_ = makeIntSpin(1, 16, 2);
    readerThreadsSpin_->setEnabled(false);
    connect(overrideReaderCheck_, &QCheckBox::toggled, readerThreadsSpin_, &QWidget::setEnabled);

    overrideWriterCheck_ = new QCheckBox(ct::i18n::tr("Override TIFF Writer Threads"));
    writerThreadsSpin_ = makeIntSpin(1, 32, 4);
    writerThreadsSpin_->setEnabled(false);
    connect(overrideWriterCheck_, &QCheckBox::toggled, writerThreadsSpin_, &QWidget::setEnabled);

    overrideCpuCheck_ = new QCheckBox(ct::i18n::tr("Override CPU Worker Threads"));
    cpuThreadsSpin_ = makeIntSpin(1, 64, 8);
    cpuThreadsSpin_->setEnabled(false);
    connect(overrideCpuCheck_, &QCheckBox::toggled, cpuThreadsSpin_, &QWidget::setEnabled);

    fHw->addRow(overrideSlabCheck_, slabNzSpin_);
    fHw->addRow(overrideReaderCheck_, readerThreadsSpin_);
    fHw->addRow(overrideWriterCheck_, writerThreadsSpin_);
    fHw->addRow(overrideCpuCheck_, cpuThreadsSpin_);
    fHw->addRow(ui::createDividerLine(paramTabs_));

    hwScheduleSummaryLabel_ = makeNoteLabel(QStringLiteral("—"));
    fHw->addRow(ct::i18n::tr("Active Plan"), hwScheduleSummaryLabel_);

    // Wire live ROI & schedule updates
    const auto roiSpins = {xMinSpin_, xMaxSpin_, yMinSpin_, yMaxSpin_, zMinSpin_, zMaxSpin_};
    for (auto *sp : roiSpins) {
        connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
            if (syncingUi_) return;
            syncRoiToCanvases();
            refreshScheduleSummary();
        });
    }
    connect(previewZSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double z) {
        if (syncingUi_) return;
        syncPreviewZUi(z);
    });
    connect(previewZSlider_, &QSlider::valueChanged, this, [this](int val) {
        if (syncingUi_) return;
        syncPreviewZUi(static_cast<double>(val) * 0.1);
    });

    connect(corSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double cor) {
        if (front0Canvas_) front0Canvas_->setCurrentCorPx(cor);
        if (side90Canvas_) side90Canvas_->setCurrentCorPx(cor);
    });
    const auto schedChanged = [this]() { refreshScheduleSummary(); };
    connect(voxelSizeSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, schedChanged);
    connect(detRowsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);
    connect(detColsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);
    connect(hwProfileCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, schedChanged);
    connect(overrideSlabCheck_, &QCheckBox::toggled, this, schedChanged);
    connect(slabNzSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);
    connect(overrideReaderCheck_, &QCheckBox::toggled, this, schedChanged);
    connect(readerThreadsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);
    connect(overrideWriterCheck_, &QCheckBox::toggled, this, schedChanged);
    connect(writerThreadsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);
    connect(overrideCpuCheck_, &QCheckBox::toggled, this, schedChanged);
    connect(cpuThreadsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, schedChanged);

    updateAirModeControlStates();
}

helical::HelicalGeometryParams HelicalReconStudioDialog::readParamsFromUi() const {
    helical::HelicalGeometryParams p;
    p.sodMm = sodSpin_->value();
    p.sddMm = sddSpin_->value();
    p.pixelSizeMm = pixelSizeSpin_->value();
    p.voxelSizeMm = voxelSizeSpin_->value();
    p.pitchMmPerTurn = pitchSpin_->value();
    p.turns = turnsSpin_->value();
    p.projsPerTurn = projsPerTurnSpin_->value();
    p.totalFrames = totalFramesSpin_->value();
    p.detRows = detRowsSpin_->value();
    p.detCols = detColsSpin_->value();
    p.uCorPx = corSpin_->value();
    p.rotationDir = static_cast<helical::RotationDirection>(rotDirCombo_->currentData().toInt());
    p.helicalDir = static_cast<helical::HelicalDirection>(helicalDirCombo_->currentData().toInt());
    p.verticalFlip = vFlipCheck_->isChecked();
    p.rebinRows = rebinRowsSpin_->value();
    p.tdSmooth = tdSmoothSpin_->value();
    p.airMode = static_cast<helical::AirFieldMode>(airModeCombo_->currentData().toInt());
    p.airFrameStart = airStartSpin_->value();
    p.airFrameEnd = airEndSpin_->value();
    p.airExternalPath = airFileEdit_->text().trimmed();
    p.airFixedValue = airFixedSpin_->value();
    p.perViewAirDriftNorm = airDriftCheck_->isChecked();
    p.airBorderWidthPx = airBorderSpin_->value();
    p.rawHeaderBytes = rawHeaderBytesSpin_->value();
    p.rawBigEndian = rawBigEndianCheck_->isChecked();
    return p;
}

void HelicalReconStudioDialog::applyParamsToUi(const helical::HelicalGeometryParams &p) {
    syncingUi_ = true;
    sodSpin_->setValue(p.sodMm);
    sddSpin_->setValue(p.sddMm);
    pixelSizeSpin_->setValue(p.pixelSizeMm);
    voxelSizeSpin_->setValue(p.voxelSizeMm);
    pitchSpin_->setValue(p.pitchMmPerTurn);
    turnsSpin_->setValue(p.turns);
    projsPerTurnSpin_->setValue(p.projsPerTurn);
    totalFramesSpin_->setValue(p.totalFrames);
    detRowsSpin_->setValue(p.detRows);
    detColsSpin_->setValue(p.detCols);
    corSpin_->setValue(p.uCorPx);
    rotDirCombo_->setCurrentIndex(rotDirCombo_->findData(static_cast<int>(p.rotationDir)));
    helicalDirCombo_->setCurrentIndex(helicalDirCombo_->findData(static_cast<int>(p.helicalDir)));
    vFlipCheck_->setChecked(p.verticalFlip);
    rebinRowsSpin_->setValue(p.rebinRows);
    tdSmoothSpin_->setValue(p.tdSmooth);
    airModeCombo_->setCurrentIndex(airModeCombo_->findData(static_cast<int>(p.airMode)));
    airStartSpin_->setValue(p.airFrameStart);
    airEndSpin_->setValue(p.airFrameEnd);
    airFileEdit_->setText(p.airExternalPath);
    airFixedSpin_->setValue(p.airFixedValue);
    airDriftCheck_->setChecked(p.perViewAirDriftNorm);
    airBorderSpin_->setValue(p.airBorderWidthPx);
    rawHeaderBytesSpin_->setValue(p.rawHeaderBytes);
    rawBigEndianCheck_->setChecked(p.rawBigEndian);
    syncingUi_ = false;
    updateAirModeControlStates();
}

helical::HelicalRoiBox HelicalReconStudioDialog::readRoiFromUi() const {
    helical::HelicalRoiBox r;
    r.xMinMm = std::min(xMinSpin_->value(), xMaxSpin_->value());
    r.xMaxMm = std::max(xMinSpin_->value(), xMaxSpin_->value());
    r.yMinMm = std::min(yMinSpin_->value(), yMaxSpin_->value());
    r.yMaxMm = std::max(yMinSpin_->value(), yMaxSpin_->value());
    r.zMinMm = std::min(zMinSpin_->value(), zMaxSpin_->value());
    r.zMaxMm = std::max(zMinSpin_->value(), zMaxSpin_->value());
    return r;
}

void HelicalReconStudioDialog::applyRoiToUi(const helical::HelicalRoiBox &roi) {
    syncingUi_ = true;
    xMinSpin_->setValue(roi.xMinMm);
    xMaxSpin_->setValue(roi.xMaxMm);
    yMinSpin_->setValue(roi.yMinMm);
    yMaxSpin_->setValue(roi.yMaxMm);
    zMinSpin_->setValue(roi.zMinMm);
    zMaxSpin_->setValue(roi.zMaxMm);
    previewZSlider_->setRange(static_cast<int>(std::floor(roi.zMinMm * 10.0)),
                              static_cast<int>(std::ceil(roi.zMaxMm * 10.0)));
    const double clampedZ = std::clamp(previewZSpin_->value(), roi.zMinMm, roi.zMaxMm);
    previewZSpin_->setValue(clampedZ);
    previewZSlider_->setValue(static_cast<int>(std::llround(clampedZ * 10.0)));
    syncingUi_ = false;
    syncRoiToCanvases();
    refreshScheduleSummary();
}

helical::HelicalExportOptions HelicalReconStudioDialog::readExportOptsFromUi() const {
    helical::HelicalExportOptions o;
    o.outputDir = outputDirEdit_->text().trimmed();
    o.filePrefix = filePrefixEdit_->text().trimmed();
    if (o.filePrefix.isEmpty()) o.filePrefix = QStringLiteral("slice_");
    o.bitDepth = static_cast<helical::OutputBitDepth>(bitDepthCombo_->currentData().toInt());
    o.autoEstimateWindow = autoWindowCheck_->isChecked();
    o.floatMin = static_cast<float>(floatMinSpin_->value());
    o.floatMax = static_cast<float>(floatMaxSpin_->value());
    o.skipExistingSlabs = skipExistingCheck_->isChecked();
    o.writeMetadataJson = writeMetaCheck_->isChecked();
    return o;
}

helical::HardwareProfile HelicalReconStudioDialog::readHardwareProfile() const {
    return static_cast<helical::HardwareProfile>(hwProfileCombo_->currentData().toInt());
}

helical::HardwareOverrides HelicalReconStudioDialog::readHardwareOverrides() const {
    helical::HardwareOverrides o;
    o.overrideSlabNz = overrideSlabCheck_->isChecked();
    o.slabNz = slabNzSpin_->value();
    o.overrideReaderThreads = overrideReaderCheck_->isChecked();
    o.readerThreads = readerThreadsSpin_->value();
    o.overrideWriterThreads = overrideWriterCheck_->isChecked();
    o.writerThreads = writerThreadsSpin_->value();
    o.overrideCpuThreads = overrideCpuCheck_->isChecked();
    o.cpuThreads = cpuThreadsSpin_->value();
    return o;
}

void HelicalReconStudioDialog::updateAirModeControlStates() {
    const auto mode = static_cast<helical::AirFieldMode>(airModeCombo_->currentData().toInt());
    const bool isRange = (mode == helical::AirFieldMode::CustomFrameRange);
    const bool isExt = (mode == helical::AirFieldMode::ExternalFile);
    const bool isFixed = (mode == helical::AirFieldMode::FixedScalar);
    airStartSpin_->setEnabled(isRange);
    airEndSpin_->setEnabled(isRange);
    airFileEdit_->setEnabled(isExt);
    airBrowseBtn_->setEnabled(isExt);
    airFixedSpin_->setEnabled(isFixed);
}

void HelicalReconStudioDialog::syncRoiToCanvases() {
    const auto roi = readRoiFromUi();
    if (front0Canvas_) front0Canvas_->setRoiMm(roi.yMinMm, roi.yMaxMm, roi.zMinMm, roi.zMaxMm);
    if (side90Canvas_) side90Canvas_->setRoiMm(roi.xMinMm, roi.xMaxMm, roi.zMinMm, roi.zMaxMm);
    updateSliceOverlayRoi();
}

void HelicalReconStudioDialog::syncPreviewZUi(double zMm) {
    syncingUi_ = true;
    previewZSpin_->setValue(zMm);
    previewZSlider_->setValue(static_cast<int>(std::llround(zMm * 10.0)));
    syncingUi_ = false;
    if (front0Canvas_) front0Canvas_->setPreviewZMm(zMm);
    if (side90Canvas_) side90Canvas_->setPreviewZMm(zMm);
}

void HelicalReconStudioDialog::refreshScheduleSummary() {
    const auto p = readParamsFromUi();
    const auto roi = readRoiFromUi();
    const int nx = roi.nx(p.voxelSizeMm);
    const int ny = roi.ny(p.voxelSizeMm);
    const int nz = roi.nz(p.voxelSizeMm);
    const double estGb16 = static_cast<double>(nx) * ny * nz * 2.0 / (1024.0 * 1024.0 * 1024.0);
    volumeDimsLabel_->setText(
        ct::i18n::tr("%1 × %2 × %3 voxels (%4 × %5 × %6 mm · ~%7 GB 16-bit)")
            .arg(nx).arg(ny).arg(nz)
            .arg(roi.widthMm(), 0, 'f', 1)
            .arg(roi.heightMm(), 0, 'f', 1)
            .arg(roi.depthMm(), 0, 'f', 1)
            .arg(estGb16, 0, 'f', 2));

    const auto expOpts = readExportOptsFromUi();
    const auto sched = helical::computeHardwareSchedule(
        hwCaps_, p, roi, readHardwareProfile(), readHardwareOverrides(), expOpts.bitDepth);
    hwScheduleSummaryLabel_->setText(
        sched.memoryInsufficient && !sched.memoryWarning.isEmpty()
            ? (sched.summaryText + QStringLiteral("\n") + sched.memoryWarning)
            : sched.summaryText);
    if (!overrideSlabCheck_->isChecked()) slabNzSpin_->setValue(sched.slabNz);
    if (!overrideReaderCheck_->isChecked()) readerThreadsSpin_->setValue(sched.ioReaderThreads);
    if (!overrideWriterCheck_->isChecked()) writerThreadsSpin_->setValue(sched.tiffWriterThreads);
    if (!overrideCpuCheck_->isChecked()) cpuThreadsSpin_->setValue(sched.cpuWorkerThreads);
}

} // namespace ct::detail
