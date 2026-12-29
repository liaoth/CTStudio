#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/helical/HelicalRawIO.h"
#include "processing/recon/ReconScheduler.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QFormLayout>
#include <QHBoxLayout>
#include <QScrollArea>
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
    form->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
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
    paramTabs_->setMinimumWidth(220);
    paramTabs_->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Expanding);

    // -------------------------------------------------------------------------
    // Tab 1: Data & Geometry (shared + modality-specific sections)
    // -------------------------------------------------------------------------
    QFormLayout *fGeom = addScrollFormTab(paramTabs_, ct::i18n::tr("Geometry"));

    inputDirEdit_ = new QLineEdit;
    inputDirEdit_->setObjectName(QStringLiteral("HelicalInputDirEdit"));
    inputDirEdit_->setPlaceholderText(ct::i18n::tr("Select projection folder (.rvct / .tif / raw / CTStudio)..."));
    connect(inputDirEdit_, &QLineEdit::textChanged, this, [this]() {
        if (syncingUi_ || busy_) return;
        setBusyState(false, isLoadedInputMatchingCurrentDir()
                                ? ct::i18n::tr("Scouts Ready")
                                : ct::i18n::tr("Reload Required"));
    });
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

    sodSpin_ = makeDblSpin(1.0, 5000.0, 500.0, 4, 0.5, QStringLiteral(" mm"));
    sddSpin_ = makeDblSpin(2.0, 10000.0, 1000.0, 4, 0.5, QStringLiteral(" mm"));
    pixelSizeSpin_ = makeDblSpin(0.001, 10.0, 0.139, 5, 0.001, QStringLiteral(" mm"));
    voxelSizeSpin_ = makeDblSpin(0.0005, 10.0, 0.0695, 7, 0.0005, QStringLiteral(" mm"));
    totalFramesSpin_ = makeIntSpin(16, 200000, 1440);
    detRowsSpin_ = makeIntSpin(16, 16384, 2120, QStringLiteral(" px"));
    detColsSpin_ = makeIntSpin(16, 16384, 3022, QStringLiteral(" px"));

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
    rotDirCombo_->addItem(ct::i18n::tr("Clockwise (CW)"), static_cast<int>(recon::RotationDirection::Clockwise));
    rotDirCombo_->addItem(ct::i18n::tr("Counter-Clockwise (CCW)"),
                          static_cast<int>(recon::RotationDirection::CounterClockwise));

    vFlipCheck_ = new QCheckBox(ct::i18n::tr("Vertical Flip (Row 0 = +Z Top)"));
    vFlipCheck_->setChecked(true);
    vCenterSpin_ = makeDblSpin(0.0, 16384.0, 511.5, 2, 0.5, QStringLiteral(" px"));
    rawForceBinaryCheck_ = new QCheckBox(ct::i18n::tr("Force RAW Binary Read"));
    rawHeaderBytesSpin_ = makeIntSpin(0, 1048576, 256, QStringLiteral(" B"));
    rawPixelTypeCombo_ = makeSafeCombo();
    rawPixelTypeCombo_->addItem(QStringLiteral("UInt8 (8-bit)"), static_cast<int>(recon::RawProjectionPixelType::UInt8));
    rawPixelTypeCombo_->addItem(QStringLiteral("UInt16 (16-bit)"), static_cast<int>(recon::RawProjectionPixelType::UInt16));
    rawPixelTypeCombo_->addItem(QStringLiteral("Int16 (16-bit signed)"), static_cast<int>(recon::RawProjectionPixelType::Int16));
    rawPixelTypeCombo_->addItem(QStringLiteral("UInt32 (32-bit)"), static_cast<int>(recon::RawProjectionPixelType::UInt32));
    rawPixelTypeCombo_->addItem(QStringLiteral("Int32 (32-bit signed)"), static_cast<int>(recon::RawProjectionPixelType::Int32));
    rawPixelTypeCombo_->addItem(QStringLiteral("Float32 (32-bit float)"), static_cast<int>(recon::RawProjectionPixelType::Float32));
    rawPixelTypeCombo_->setCurrentIndex(rawPixelTypeCombo_->findData(static_cast<int>(recon::RawProjectionPixelType::Float32)));
    rawBigEndianCheck_ = new QCheckBox(ct::i18n::tr("Raw Big-Endian"));
    rawSizeValidationLabel_ = makeNoteLabel(QString());

    fGeom->addRow(ct::i18n::tr("SOD"), sodSpin_);
    fGeom->addRow(ct::i18n::tr("SDD"), sddSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Pixel Size"), pixelSizeSpin_);
    fGeom->addRow(ct::i18n::tr("Voxel Size"), voxRow);
    fGeom->addRow(ct::i18n::tr("Total Frames"), totalFramesSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Rows (H)"), detRowsSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Cols (W)"), detColsSpin_);
    fGeom->addRow(ct::i18n::tr("Detector Center (v)"), vCenterSpin_);
    fGeom->addRow(ct::i18n::tr("Rotation Direction"), rotDirCombo_);
    fGeom->addRow(vFlipCheck_);
    fGeom->addRow(ui::createDividerLine(paramTabs_));

    // CBCT / Fan / CL geometry sections (ReconStudioCbctParams.cpp)
    buildCbctGeometrySection(fGeom);
    buildFanClGeometrySections(fGeom);

    // Helical-specific geometry section
    helicalGeomPanel_ = new QWidget(paramTabs_);
    auto *hf = new QFormLayout(helicalGeomPanel_);
    hf->setContentsMargins(0, 0, 0, 0);
    hf->setVerticalSpacing(7);
    hf->setHorizontalSpacing(10);
    hf->setRowWrapPolicy(QFormLayout::DontWrapRows);
    hf->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    pitchSpin_ = makeDblSpin(0.0, 2000.0, 85.0, 3, 0.5, QStringLiteral(" mm/rev"));
    turnsSpin_ = makeDblSpin(0.5, 200.0, 5.0, 3, 0.5, QStringLiteral(" rev"));
    projsPerTurnSpin_ = makeIntSpin(16, 20000, 1440);
    helicalDirCombo_ = makeSafeCombo();
    helicalDirCombo_->addItem(ct::i18n::tr("Upward (+Z)"), static_cast<int>(recon::HelicalDirection::Upward));
    helicalDirCombo_->addItem(ct::i18n::tr("Downward (-Z)"), static_cast<int>(recon::HelicalDirection::Downward));
    rebinRowsSpin_ = makeIntSpin(128, 4096, 1024);
    tdSmoothSpin_ = makeDblSpin(0.001, 0.2, 0.008, 4, 0.002);

    hf->addRow(ct::i18n::tr("Helical Pitch"), pitchSpin_);
    hf->addRow(ct::i18n::tr("Turns"), turnsSpin_);
    hf->addRow(ct::i18n::tr("Projections / Turn"), projsPerTurnSpin_);
    hf->addRow(ct::i18n::tr("Helical Direction"), helicalDirCombo_);
    hf->addRow(ct::i18n::tr("Katsevich Rebin Rows"), rebinRowsSpin_);
    hf->addRow(ct::i18n::tr("Tam-Danielsson Smooth"), tdSmoothSpin_);
    fGeom->addRow(helicalGeomPanel_);

    fGeom->addRow(ui::createDividerLine(paramTabs_));
    fGeom->addRow(rawForceBinaryCheck_);
    fGeom->addRow(ct::i18n::tr("RAW Pixel Type"), rawPixelTypeCombo_);
    fGeom->addRow(ct::i18n::tr("RAW Header Offset"), rawHeaderBytesSpin_);
    fGeom->addRow(rawBigEndianCheck_);
    fGeom->addRow(rawSizeValidationLabel_);

    // -------------------------------------------------------------------------
    // Tab 2: Dark / Air Normalization & COR Calibration
    // -------------------------------------------------------------------------
    QFormLayout *fCor = addScrollFormTab(paramTabs_, ct::i18n::tr("Dark / Air / COR"));

    centerPolicyCombo_ = makeSafeCombo();
    centerPolicyCombo_->addItem(ct::i18n::tr("Auto Image Calibration"),
                                static_cast<int>(recon::ReconCenterPolicy::AutoCalibrate));
    centerPolicyCombo_->addItem(ct::i18n::tr("Acquisition Geometry (Direct)"),
                                static_cast<int>(recon::ReconCenterPolicy::AcquisitionGeometryDirect));
    centerPolicyCombo_->addItem(ct::i18n::tr("Manual Fixed (u / v)"),
                                static_cast<int>(recon::ReconCenterPolicy::ManualFixed));
    connect(centerPolicyCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateCenterPolicyUi);
    centerSourceLabel_ = makeNoteLabel(ct::i18n::tr("Source: Auto / Manual"));
    centerSourceLabel_->setMinimumWidth(120);
    corResultLabel_ = makeNoteLabel(ct::i18n::tr("Enter COR manually or run One-Click COR."));
    corResultLabel_->setMinimumWidth(120);
    fCor->addRow(ct::i18n::tr("Center Mode"), centerPolicyCombo_);
    fCor->addRow(ct::i18n::tr("Center Source"), centerSourceLabel_);
    fCor->addRow(ct::i18n::tr("Calibration Status"), corResultLabel_);

    corSpin_ = makeDblSpin(0.0, 16384.0, 1011.0, 2, 0.5, QStringLiteral(" px"));
    auto *corBox = new QVBoxLayout;
    corBox->setContentsMargins(0, 0, 0, 0);
    corBox->setSpacing(4);
    corBox->addWidget(corSpin_);

    auto *nudgeRow = new QHBoxLayout;
    nudgeRow->setContentsMargins(0, 0, 0, 0);
    nudgeRow->setSpacing(4);
    corNudgeBtns_.clear();
    auto addNudge = [&](const QString &lbl, double delta) {
        auto *b = new QPushButton(lbl);
        b->setAutoDefault(false);
        b->setMinimumWidth(40);
        connect(b, &QPushButton::clicked, this, [this, delta]() {
            corSpin_->setValue(corSpin_->value() + delta);
            if (corStrip_) corStrip_->setSelectedCorPx(corSpin_->value());
        });
        corNudgeBtns_.push_back(b);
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

    fCor->addRow(corUseProjInitCheck_);
    fCor->addRow(ct::i18n::tr("Coarse Half-Range"), corCoarseHalfSpin_);
    fCor->addRow(ct::i18n::tr("Coarse Step"), corCoarseStepSpin_);
    fCor->addRow(ct::i18n::tr("Fine Half-Range"), corFineHalfSpin_);
    fCor->addRow(ct::i18n::tr("Fine Step"), corFineStepSpin_);
    fCor->addRow(ct::i18n::tr("Sweep Resolution"), corBinCombo_);
    fCor->addRow(ui::createDividerLine(paramTabs_));

    buildDarkFieldSection(fCor);

    airModeCombo_ = makeSafeCombo();
    airModeCombo_->addItem(ct::i18n::tr("Auto Pure-Air 2D Plane"), static_cast<int>(recon::AirFieldMode::AutoPureAirPlane));
    airModeCombo_->addItem(ct::i18n::tr("Custom Frame Range"), static_cast<int>(recon::AirFieldMode::CustomFrameRange));
    airModeCombo_->addItem(ct::i18n::tr("External Flat-Field File"), static_cast<int>(recon::AirFieldMode::ExternalFile));
    airModeCombo_->addItem(ct::i18n::tr("Fixed Scalar I0"), static_cast<int>(recon::AirFieldMode::FixedScalar));
    connect(airModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateAirModeControlStates);

    airStartSpin_ = makeIntSpin(0, 200000, 0);
    airEndSpin_ = makeIntSpin(0, 200000, 4);
    auto *airRangeRow = new QHBoxLayout;
    airRangeRow->setContentsMargins(0, 0, 0, 0);
    airRangeRow->addWidget(airStartSpin_);
    airRangeRow->addWidget(new QLabel(QStringLiteral("..")));
    airRangeRow->addWidget(airEndSpin_);

    airFileEdit_ = new QLineEdit;
    airBrowseBtn_ = new QPushButton(ct::i18n::tr("Browse"));
    airBrowseBtn_->setAutoDefault(false);
    IconManager::instance().bind(airBrowseBtn_, QStringLiteral("folder_open"), 16);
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
    // Tab 3: Artifact Correction (RAR / BHC / MAR reserved)
    // -------------------------------------------------------------------------
    buildArtifactsTab();

    // -------------------------------------------------------------------------
    // Tab 4: ROI & Full-Volume Export
    // -------------------------------------------------------------------------
    QFormLayout *fRoi = addScrollFormTab(paramTabs_, ct::i18n::tr("ROI / Export"));

    xMinSpin_ = makeDblSpin(-500.0, 500.0, -34.0, 2, 1.0, QStringLiteral(" mm"));
    xMaxSpin_ = makeDblSpin(-500.0, 500.0, 34.0, 2, 1.0, QStringLiteral(" mm"));
    yMinSpin_ = makeDblSpin(-500.0, 500.0, -34.0, 2, 1.0, QStringLiteral(" mm"));
    yMaxSpin_ = makeDblSpin(-500.0, 500.0, 34.0, 2, 1.0, QStringLiteral(" mm"));
    zMinSpin_ = makeDblSpin(-2000.0, 2000.0, -34.0, 2, 2.0, QStringLiteral(" mm"));
    zMaxSpin_ = makeDblSpin(-2000.0, 2000.0, 34.0, 2, 2.0, QStringLiteral(" mm"));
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
        if (scanInfo_.valid) applyRoiToUi(scanInfo_.suggestedRoi);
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
    bitDepthCombo_->addItem(ct::i18n::tr("16-bit Lossless TIFF (Recommended)"), static_cast<int>(recon::OutputBitDepth::UInt16));
    bitDepthCombo_->addItem(ct::i18n::tr("32-bit Float TIFF"), static_cast<int>(recon::OutputBitDepth::Float32));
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
    // Tab 5: Dynamic Hardware Scheduler
    // -------------------------------------------------------------------------
    QFormLayout *fHw = addScrollFormTab(paramTabs_, ct::i18n::tr("Hardware Schedule"));
    hwDetectedLabel_ = makeNoteLabel(QStringLiteral("—"));
    fHw->addRow(ct::i18n::tr("Detected Hardware"), hwDetectedLabel_);

    hwProfileCombo_ = makeSafeCombo();
    hwProfileCombo_->addItem(ct::i18n::tr("Auto Maximize (Dynamic VRAM / RAM / Multi-Thread)"),
                             static_cast<int>(recon::HardwareProfile::AutoMaximize));
    hwProfileCombo_->addItem(ct::i18n::tr("Balanced (Desktop Headroom)"),
                             static_cast<int>(recon::HardwareProfile::Balanced));
    hwProfileCombo_->addItem(ct::i18n::tr("Safe Low-VRAM"),
                             static_cast<int>(recon::HardwareProfile::SafeLowVram));
    hwProfileCombo_->addItem(ct::i18n::tr("CPU Only (Reference Fallback)"),
                             static_cast<int>(recon::HardwareProfile::CpuOnly));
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

    for (auto *sp : {xMinSpin_, xMaxSpin_, yMinSpin_, yMaxSpin_, zMinSpin_, zMaxSpin_}) {
        connect(sp, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this]() {
            if (syncingUi_) return;
            syncRoiToCanvases();
            refreshScheduleSummary();
        });
    }
    connect(previewZSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double z) {
        if (!syncingUi_) syncPreviewZUi(z);
    });
    connect(previewZSlider_, &QSlider::valueChanged, this, [this](int val) {
        if (!syncingUi_) syncPreviewZUi(static_cast<double>(val) * 0.1);
    });
    connect(corSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double cor) {
        if (front0Canvas_) front0Canvas_->setCurrentCorPx(cor);
        if (side90Canvas_) side90Canvas_->setCurrentCorPx(cor);
        if (!syncingUi_ && centerPolicyCombo_ &&
            static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt()) !=
                recon::ReconCenterPolicy::AcquisitionGeometryDirect) {
            updateCenterPolicyUi();
        }
    });
    if (vCenterSpin_) {
        connect(vCenterSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double) {
            if (!syncingUi_ && centerPolicyCombo_ &&
                static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt()) !=
                    recon::ReconCenterPolicy::AcquisitionGeometryDirect) {
                updateCenterPolicyUi();
            }
        });
    }
    connect(vFlipCheck_, &QCheckBox::toggled, this, [this](bool) {
        if (syncingUi_ || !vCenterSpin_ || !detRowsSpin_) return;
        const int rows = detRowsSpin_->value();
        if (rows > 1) {
            const double mirrored = static_cast<double>(rows - 1) - vCenterSpin_->value();
            if (mirrored >= 0.0 && mirrored <= static_cast<double>(rows - 1)) {
                vCenterSpin_->setValue(mirrored);
            }
        }
    });

    const auto schedChanged = [this]() { refreshScheduleSummary(); };
    connect(voxelSizeSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, schedChanged);
    connect(detRowsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() {
        refreshScheduleSummary();
        updateRawSizeValidation();
    });
    connect(detColsSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() {
        refreshScheduleSummary();
        updateRawSizeValidation();
    });
    connect(rawHeaderBytesSpin_, QOverload<int>::of(&QSpinBox::valueChanged), this, [this]() { updateRawSizeValidation(); });
    connect(rawPixelTypeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() { updateRawSizeValidation(); });
    connect(rawForceBinaryCheck_, &QCheckBox::toggled, this, [this]() { updateRawSizeValidation(); });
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
    updateCenterPolicyUi();
}

recon::ReconGeometry HelicalReconStudioDialog::readGeometryFromUi() const {
    // Start from the loaded/measured base geometry so non-UI fields (notably TX stage offset)
    // are preserved across UI round-trips and batch-queue saves; overwrite only user-editable fields.
    recon::ReconGeometry g = baseGeometry_;
    g.modality = readModalityFromUi();
    g.sodMm = sodSpin_->value();
    g.sddMm = sddSpin_->value();
    g.pixelWidthMm = pixelSizeSpin_->value();
    g.pixelHeightMm = pixelSizeSpin_->value();
    g.voxelWidthMm = voxelSizeSpin_->value();
    g.voxelHeightMm = voxelSizeSpin_->value();
    g.totalFrames = totalFramesSpin_->value();
    g.detRows = detRowsSpin_->value();
    g.detCols = detColsSpin_->value();
    if (centerPolicyCombo_) {
        g.centerPolicy = static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt());
    }
    g.uCorPx = corSpin_->value();
    g.vCenterPx = vCenterSpin_ ? vCenterSpin_->value() : (0.5 * std::max(1, g.detRows - 1));
    g.detectorTiltDeg = detTiltSpin_ ? detTiltSpin_->value() : 0.0;
    g.rotationDir = static_cast<recon::RotationDirection>(rotDirCombo_->currentData().toInt());
    g.verticalFlip = vFlipCheck_->isChecked();
    g.startAngleDeg = startAngleSpin_ ? startAngleSpin_->value() : 0.0;
    g.angularSpanDeg = angularSpanSpin_ ? angularSpanSpin_->value() : 360.0;
    g.anglesDeg = loadedAnglesDeg_;
    if (shortScanCombo_) {
        g.shortScanMode = static_cast<recon::ShortScanMode>(shortScanCombo_->currentData().toInt());
    }
    if (offsetScanCheck_) g.offsetScan = offsetScanCheck_->isChecked();
    if (filterKernelCombo_) {
        g.filterKernel = static_cast<recon::FdkFilterKernel>(filterKernelCombo_->currentData().toInt());
    }
    if (projectorModelCombo_) {
        g.projectorModel = static_cast<recon::ProjectorModel>(projectorModelCombo_->currentData().toInt());
    }

    g.pitchMmPerTurn = pitchSpin_->value();
    g.turns = turnsSpin_->value();
    g.projsPerTurn = projsPerTurnSpin_->value();
    g.helicalDir = static_cast<recon::HelicalDirection>(helicalDirCombo_->currentData().toInt());
    g.rebinRows = rebinRowsSpin_->value();
    g.tdSmooth = tdSmoothSpin_->value();

    g.darkFlat.darkMode = darkModeCombo_
                              ? static_cast<recon::DarkFieldMode>(darkModeCombo_->currentData().toInt())
                              : recon::DarkFieldMode::None;
    g.darkFlat.darkExternalPath = darkFileEdit_ ? darkFileEdit_->text().trimmed() : QString();
    g.darkFlat.darkFixedValue = darkFixedSpin_ ? darkFixedSpin_->value() : 0.0;
    g.darkFlat.airMode = static_cast<recon::AirFieldMode>(airModeCombo_->currentData().toInt());
    g.darkFlat.airFrameStart = airStartSpin_->value();
    g.darkFlat.airFrameEnd = airEndSpin_->value();
    g.darkFlat.airExternalPath = airFileEdit_->text().trimmed();
    g.darkFlat.airFixedValue = airFixedSpin_->value();
    g.darkFlat.perViewAirDriftNorm = airDriftCheck_->isChecked();
    g.darkFlat.airBorderWidthPx = airBorderSpin_->value();

    readFanClGeometryFromUi(&g);
    readArtifactsFromUi(&g.artifacts);

    g.rawHeaderBytes = rawHeaderBytesSpin_->value();
    g.rawPixelType = rawPixelTypeCombo_
                         ? static_cast<recon::RawProjectionPixelType>(rawPixelTypeCombo_->currentData().toInt())
                         : recon::RawProjectionPixelType::Float32;
    g.rawBigEndian = rawBigEndianCheck_->isChecked();
    g.forceRawBinary = rawForceBinaryCheck_ && rawForceBinaryCheck_->isChecked();
    return g;
}

void HelicalReconStudioDialog::applyGeometryToUi(const recon::ReconGeometry &g) {
    baseGeometry_ = g;
    syncingUi_ = true;
    setModality(g.modality);
    sodSpin_->setValue(g.sodMm);
    sddSpin_->setValue(g.sddMm);
    pixelSizeSpin_->setValue(g.pixelWidthMm);
    voxelSizeSpin_->setValue(g.voxelWidthMm);
    totalFramesSpin_->setValue(g.totalFrames);
    detRowsSpin_->setValue(g.detRows);
    detColsSpin_->setValue(g.detCols);
    if (centerPolicyCombo_) {
        const int idx = centerPolicyCombo_->findData(static_cast<int>(g.centerPolicy));
        if (idx >= 0) centerPolicyCombo_->setCurrentIndex(idx);
    }
    corSpin_->setValue(g.uCorPx);
    if (vCenterSpin_) vCenterSpin_->setValue(g.vCenterPx);
    if (detTiltSpin_) detTiltSpin_->setValue(g.detectorTiltDeg);
    if (startAngleSpin_) startAngleSpin_->setValue(g.startAngleDeg);
    if (angularSpanSpin_) angularSpanSpin_->setValue(g.angularSpanDeg);
    loadedAnglesDeg_ = g.anglesDeg;
    if (shortScanCombo_) {
        shortScanCombo_->setCurrentIndex(shortScanCombo_->findData(static_cast<int>(g.shortScanMode)));
    }
    if (offsetScanCheck_) offsetScanCheck_->setChecked(g.offsetScan);
    if (filterKernelCombo_) {
        filterKernelCombo_->setCurrentIndex(filterKernelCombo_->findData(static_cast<int>(g.filterKernel)));
    }
    if (projectorModelCombo_) {
        projectorModelCombo_->setCurrentIndex(projectorModelCombo_->findData(static_cast<int>(g.projectorModel)));
    }
    rotDirCombo_->setCurrentIndex(rotDirCombo_->findData(static_cast<int>(g.rotationDir)));
    vFlipCheck_->setChecked(g.verticalFlip);
    pitchSpin_->setValue(g.pitchMmPerTurn);
    turnsSpin_->setValue(g.turns);
    projsPerTurnSpin_->setValue(g.projsPerTurn);
    helicalDirCombo_->setCurrentIndex(helicalDirCombo_->findData(static_cast<int>(g.helicalDir)));
    rebinRowsSpin_->setValue(g.rebinRows);
    tdSmoothSpin_->setValue(g.tdSmooth);

    if (darkModeCombo_) {
        darkModeCombo_->setCurrentIndex(darkModeCombo_->findData(static_cast<int>(g.darkFlat.darkMode)));
    }
    if (darkFileEdit_) darkFileEdit_->setText(g.darkFlat.darkExternalPath);
    if (darkFixedSpin_) darkFixedSpin_->setValue(g.darkFlat.darkFixedValue);
    airModeCombo_->setCurrentIndex(airModeCombo_->findData(static_cast<int>(g.darkFlat.airMode)));
    airStartSpin_->setValue(g.darkFlat.airFrameStart);
    airEndSpin_->setValue(g.darkFlat.airFrameEnd);
    airFileEdit_->setText(g.darkFlat.airExternalPath);
    airFixedSpin_->setValue(g.darkFlat.airFixedValue);
    airDriftCheck_->setChecked(g.darkFlat.perViewAirDriftNorm);
    airBorderSpin_->setValue(g.darkFlat.airBorderWidthPx);

    applyFanClGeometryToUi(g);
    applyArtifactsToUi(g.artifacts);

    rawHeaderBytesSpin_->setValue(g.rawHeaderBytes);
    if (rawPixelTypeCombo_) {
        rawPixelTypeCombo_->setCurrentIndex(rawPixelTypeCombo_->findData(static_cast<int>(g.rawPixelType)));
    }
    rawBigEndianCheck_->setChecked(g.rawBigEndian);
    if (rawForceBinaryCheck_) rawForceBinaryCheck_->setChecked(g.forceRawBinary);
    syncingUi_ = false;
    updateModalityControlStates();
    updateDarkModeControlStates();
    updateAirModeControlStates();
    updateArtifactControlStates();
    updateRawSizeValidation();
    updateCenterPolicyUi();
}

recon::ReconRoiBox HelicalReconStudioDialog::readRoiFromUi() const {
    recon::ReconRoiBox r;
    r.xMinMm = std::min(xMinSpin_->value(), xMaxSpin_->value());
    r.xMaxMm = std::max(xMinSpin_->value(), xMaxSpin_->value());
    r.yMinMm = std::min(yMinSpin_->value(), yMaxSpin_->value());
    r.yMaxMm = std::max(yMinSpin_->value(), yMaxSpin_->value());
    r.zMinMm = std::min(zMinSpin_->value(), zMaxSpin_->value());
    r.zMaxMm = std::max(zMinSpin_->value(), zMaxSpin_->value());
    return r;
}

void HelicalReconStudioDialog::applyRoiToUi(const recon::ReconRoiBox &roi) {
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

recon::ReconExportOptions HelicalReconStudioDialog::readExportOptsFromUi() const {
    recon::ReconExportOptions o;
    o.outputDir = outputDirEdit_->text().trimmed();
    o.filePrefix = filePrefixEdit_->text().trimmed();
    if (o.filePrefix.isEmpty()) o.filePrefix = QStringLiteral("slice_");
    o.bitDepth = static_cast<recon::OutputBitDepth>(bitDepthCombo_->currentData().toInt());
    o.autoEstimateWindow = autoWindowCheck_->isChecked();
    o.floatMin = static_cast<float>(floatMinSpin_->value());
    o.floatMax = static_cast<float>(floatMaxSpin_->value());
    o.skipExistingSlabs = skipExistingCheck_->isChecked();
    o.writeMetadataJson = writeMetaCheck_->isChecked();
    o.backend = readBackendFromUi();
    return o;
}

recon::HardwareProfile HelicalReconStudioDialog::readHardwareProfile() const {
    return static_cast<recon::HardwareProfile>(hwProfileCombo_->currentData().toInt());
}

recon::HardwareOverrides HelicalReconStudioDialog::readHardwareOverrides() const {
    recon::HardwareOverrides o;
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

void HelicalReconStudioDialog::updateRawSizeValidation() {
    if (!rawSizeValidationLabel_) return;
    const bool isRaw = (rawForceBinaryCheck_ && rawForceBinaryCheck_->isChecked()) ||
                       (scanInfo_.valid && scanInfo_.format == recon::ProjectionFormat::RawBinary);
    if (!isRaw || !scanInfo_.valid || scanInfo_.framePaths.isEmpty()) {
        rawSizeValidationLabel_->setVisible(false);
        return;
    }
    const auto pixType = rawPixelTypeCombo_
                             ? static_cast<recon::RawProjectionPixelType>(rawPixelTypeCombo_->currentData().toInt())
                             : recon::RawProjectionPixelType::Float32;
    QString msg;
    (void)helical::validateRawFrameFileSize(scanInfo_.framePaths.first(),
                                            detRowsSpin_->value(), detColsSpin_->value(),
                                            rawHeaderBytesSpin_->value(), pixType,
                                            nullptr, nullptr, &msg);
    rawSizeValidationLabel_->setText(msg);
    rawSizeValidationLabel_->setVisible(true);
}

void HelicalReconStudioDialog::updateAirModeControlStates() {
    const bool lockHw = scanInfo_.valid && scanInfo_.isSessionV1Archive;
    const auto mode = static_cast<recon::AirFieldMode>(airModeCombo_->currentData().toInt());
    airStartSpin_->setEnabled(!lockHw && mode == recon::AirFieldMode::CustomFrameRange);
    airEndSpin_->setEnabled(!lockHw && mode == recon::AirFieldMode::CustomFrameRange);
    airFileEdit_->setEnabled(!lockHw && mode == recon::AirFieldMode::ExternalFile);
    airBrowseBtn_->setEnabled(!lockHw && mode == recon::AirFieldMode::ExternalFile);
    airFixedSpin_->setEnabled(!lockHw && mode == recon::AirFieldMode::FixedScalar);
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
    const auto g = readGeometryFromUi();
    const auto roi = readRoiFromUi();
    const int nx = roi.nx(g.voxelWidthMm);
    const int ny = roi.ny(g.voxelWidthMm);
    const int nz = roi.nz(g.voxelHeightMm);
    const double estGb16 = static_cast<double>(nx) * ny * nz * 2.0 / (1024.0 * 1024.0 * 1024.0);
    volumeDimsLabel_->setText(
        ct::i18n::tr("%1 × %2 × %3 voxels (%4 × %5 × %6 mm · ~%7 GB 16-bit)")
            .arg(nx).arg(ny).arg(nz)
            .arg(roi.widthMm(), 0, 'f', 1)
            .arg(roi.heightMm(), 0, 'f', 1)
            .arg(roi.depthMm(), 0, 'f', 1)
            .arg(estGb16, 0, 'f', 2));

    const auto exp = readExportOptsFromUi();
    const auto sched = recon::computeUnifiedHardwareSchedule(
        hwCaps_, g, roi, readHardwareProfile(), readHardwareOverrides(), exp.bitDepth, exp.backend);
    hwScheduleSummaryLabel_->setText(sched.memoryInsufficient ? sched.memoryWarning : sched.summaryText);
}

} // namespace ct::detail
