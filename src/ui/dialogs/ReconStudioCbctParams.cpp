#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconRouter.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QScrollArea>

namespace ct::detail {
namespace {

QDoubleSpinBox *makeCbctDblSpin(double lo, double hi, double val, int dec, double step, const QString &suffix = {}) {
    auto *sp = new QDoubleSpinBox;
    sp->setRange(lo, hi);
    sp->setDecimals(dec);
    sp->setSingleStep(step);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(58);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QSpinBox *makeCbctIntSpin(int lo, int hi, int val, const QString &suffix = {}) {
    auto *sp = new QSpinBox;
    sp->setRange(lo, hi);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(58);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QComboBox *makeCbctCombo() {
    auto *cb = new QComboBox;
    cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cb->setMinimumContentsLength(8);
    cb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return cb;
}

} // namespace

QWidget *HelicalReconStudioDialog::buildModalityBar() {
    auto *bar = new QWidget(this);
    bar->setObjectName(QStringLiteral("ReconModalityBar"));
    auto *row = new QHBoxLayout(bar);
    row->setContentsMargins(0, 0, 0, 0);
    row->setSpacing(8);

    auto *modLbl = new QLabel(ct::i18n::tr("Scan Modality"), bar);
    modLbl->setObjectName(QStringLiteral("PanelField"));
    modalityCombo_ = makeCbctCombo();
    modalityCombo_->setObjectName(QStringLiteral("HelicalReconModalityCombo"));
    modalityCombo_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    modalityCombo_->setMinimumWidth(250);
    modalityCombo_->addItem(ct::i18n::tr("Cone-Beam (CBCT · LEAP)"),
                            static_cast<int>(recon::ReconModality::ConeBeam));
    modalityCombo_->addItem(ct::i18n::tr("Helical (Native Katsevich)"),
                            static_cast<int>(recon::ReconModality::Helical));
    modalityCombo_->addItem(ct::i18n::tr("Fan-Beam 2D (Unavailable)"),
                            static_cast<int>(recon::ReconModality::FanBeam));
    modalityCombo_->addItem(ct::i18n::tr("Laminography CL (Unavailable)"),
                            static_cast<int>(recon::ReconModality::Laminography));

    auto *beLbl = new QLabel(ct::i18n::tr("Backend"), bar);
    beLbl->setObjectName(QStringLiteral("PanelField"));
    backendCombo_ = makeCbctCombo();
    backendCombo_->setObjectName(QStringLiteral("HelicalReconBackendCombo"));
    backendCombo_->setSizeAdjustPolicy(QComboBox::AdjustToContents);
    backendCombo_->setMinimumWidth(195);
    backendCombo_->addItem(ct::i18n::tr("Auto (Recommended)"), static_cast<int>(recon::ReconBackendKind::Auto));
    backendCombo_->addItem(ct::i18n::tr("LEAP CUDA"), static_cast<int>(recon::ReconBackendKind::LeapCuda));
    backendCombo_->addItem(ct::i18n::tr("LEAP CPU"), static_cast<int>(recon::ReconBackendKind::LeapCpu));
    backendCombo_->addItem(ct::i18n::tr("Native Katsevich CUDA"),
                           static_cast<int>(recon::ReconBackendKind::NativeKatsevichCuda));
    backendCombo_->addItem(ct::i18n::tr("Native Katsevich CPU"),
                           static_cast<int>(recon::ReconBackendKind::NativeKatsevichCpu));

    modalityNoticeLabel_ = new QLabel(bar);
    modalityNoticeLabel_->setObjectName(QStringLiteral("PanelNote"));
    modalityNoticeLabel_->setSizePolicy(QSizePolicy::Ignored, QSizePolicy::Preferred);

    row->addWidget(modLbl);
    row->addWidget(modalityCombo_);
    row->addWidget(beLbl);
    row->addWidget(backendCombo_);
    row->addWidget(modalityNoticeLabel_, 1);

    connect(modalityCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateModalityControlStates();
        if (!syncingUi_) refreshScheduleSummary();
    });
    connect(backendCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this]() {
        updateModalityControlStates();
        if (!syncingUi_) refreshScheduleSummary();
    });
    return bar;
}

void HelicalReconStudioDialog::setModality(recon::ReconModality modality) {
    if (!modalityCombo_) return;
    const int idx = modalityCombo_->findData(static_cast<int>(modality));
    if (idx >= 0) modalityCombo_->setCurrentIndex(idx);
}

recon::ReconModality HelicalReconStudioDialog::readModalityFromUi() const {
    if (!modalityCombo_) return recon::ReconModality::ConeBeam;
    return static_cast<recon::ReconModality>(modalityCombo_->currentData().toInt());
}

recon::ReconBackendKind HelicalReconStudioDialog::readBackendFromUi() const {
    if (!backendCombo_) return recon::ReconBackendKind::Auto;
    return static_cast<recon::ReconBackendKind>(backendCombo_->currentData().toInt());
}

void HelicalReconStudioDialog::buildCbctGeometrySection(QFormLayout *fGeom) {
    cbctGeomPanel_ = new QWidget(paramTabs_);
    auto *cf = new QFormLayout(cbctGeomPanel_);
    cf->setContentsMargins(0, 0, 0, 0);
    cf->setVerticalSpacing(7);
    cf->setHorizontalSpacing(10);
    cf->setRowWrapPolicy(QFormLayout::DontWrapRows);
    cf->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    vCenterSpin_ = makeCbctDblSpin(0.0, 16384.0, 511.5, 2, 0.5, QStringLiteral(" px"));
    detTiltSpin_ = makeCbctDblSpin(-45.0, 45.0, 0.0, 3, 0.05, QStringLiteral(" deg"));
    startAngleSpin_ = makeCbctDblSpin(-3600.0, 3600.0, 0.0, 2, 1.0, QStringLiteral(" deg"));
    angularSpanSpin_ = makeCbctDblSpin(1.0, 3600.0, 360.0, 2, 1.0, QStringLiteral(" deg"));

    anglesCsvEdit_ = new QLineEdit;
    anglesCsvEdit_->setPlaceholderText(ct::i18n::tr("Optional angles.csv (overrides uniform span)"));
    anglesCsvBrowseBtn_ = new QPushButton(ct::i18n::tr("Import"));
    anglesCsvBrowseBtn_->setAutoDefault(false);
    IconManager::instance().bind(anglesCsvBrowseBtn_, QStringLiteral("folder_open"), 16);
    connect(anglesCsvBrowseBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseAnglesCsv);
    auto *csvRow = new QHBoxLayout;
    csvRow->setContentsMargins(0, 0, 0, 0);
    csvRow->setSpacing(4);
    csvRow->addWidget(anglesCsvEdit_, 1);
    csvRow->addWidget(anglesCsvBrowseBtn_);

    shortScanCombo_ = makeCbctCombo();
    shortScanCombo_->addItem(ct::i18n::tr("Auto (Parker when < 359 deg)"),
                             static_cast<int>(recon::ShortScanMode::Auto));
    shortScanCombo_->addItem(ct::i18n::tr("Off (Full 360 deg)"),
                             static_cast<int>(recon::ShortScanMode::ForceOff));
    shortScanCombo_->addItem(ct::i18n::tr("Force On (Parker Short-Scan)"),
                             static_cast<int>(recon::ShortScanMode::ForceOn));

    offsetScanCheck_ = new QCheckBox(ct::i18n::tr("Offset Detector (Half-Fan Smooth Weighting)"));

    filterKernelCombo_ = makeCbctCombo();
    filterKernelCombo_->addItem(ct::i18n::tr("Ram-Lak (Sharp)"), static_cast<int>(recon::FdkFilterKernel::RamLak));
    filterKernelCombo_->addItem(ct::i18n::tr("Shepp-Logan"), static_cast<int>(recon::FdkFilterKernel::SheppLogan));
    filterKernelCombo_->addItem(ct::i18n::tr("Cosine"), static_cast<int>(recon::FdkFilterKernel::Cosine));
    filterKernelCombo_->addItem(ct::i18n::tr("Hamming"), static_cast<int>(recon::FdkFilterKernel::Hamming));
    filterKernelCombo_->addItem(ct::i18n::tr("Hann (Smooth)"), static_cast<int>(recon::FdkFilterKernel::Hann));

    projectorModelCombo_ = makeCbctCombo();
    projectorModelCombo_->addItem(ct::i18n::tr("Separable Footprint (Recommended)"),
                                  static_cast<int>(recon::ProjectorModel::SeparableFootprint));
    projectorModelCombo_->addItem(ct::i18n::tr("Voxel-Driven"),
                                  static_cast<int>(recon::ProjectorModel::VoxelDriven));

    cf->addRow(ct::i18n::tr("Detector Center (v)"), vCenterSpin_);
    cf->addRow(ct::i18n::tr("Detector Tilt"), detTiltSpin_);
    cf->addRow(ct::i18n::tr("Start Angle"), startAngleSpin_);
    cf->addRow(ct::i18n::tr("Angular Span"), angularSpanSpin_);
    cf->addRow(ct::i18n::tr("Angles Table"), csvRow);
    cf->addRow(ct::i18n::tr("Short-Scan Mode"), shortScanCombo_);
    cf->addRow(offsetScanCheck_);
    cf->addRow(ct::i18n::tr("FDK Filter Kernel"), filterKernelCombo_);
    cf->addRow(ct::i18n::tr("Projector Model"), projectorModelCombo_);

    fGeom->addRow(cbctGeomPanel_);
}

void HelicalReconStudioDialog::buildDarkFieldSection(QFormLayout *fCor) {
    darkModeCombo_ = makeCbctCombo();
    darkModeCombo_->addItem(ct::i18n::tr("None (Dark = 0)"), static_cast<int>(recon::DarkFieldMode::None));
    darkModeCombo_->addItem(ct::i18n::tr("External Dark-Field File"),
                            static_cast<int>(recon::DarkFieldMode::ExternalFile));
    darkModeCombo_->addItem(ct::i18n::tr("Fixed Dark Level"),
                            static_cast<int>(recon::DarkFieldMode::FixedScalar));
    connect(darkModeCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateDarkModeControlStates);

    darkFileEdit_ = new QLineEdit;
    darkBrowseBtn_ = new QPushButton(ct::i18n::tr("Browse"));
    darkBrowseBtn_->setAutoDefault(false);
    IconManager::instance().bind(darkBrowseBtn_, QStringLiteral("folder_open"), 16);
    connect(darkBrowseBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseDarkFile);
    auto *darkRow = new QHBoxLayout;
    darkRow->setContentsMargins(0, 0, 0, 0);
    darkRow->addWidget(darkFileEdit_, 1);
    darkRow->addWidget(darkBrowseBtn_);

    darkFixedSpin_ = makeCbctDblSpin(0.0, 1e6, 0.0, 1, 10.0);

    fCor->addRow(ct::i18n::tr("Dark Field Mode"), darkModeCombo_);
    fCor->addRow(ct::i18n::tr("External Dark File"), darkRow);
    fCor->addRow(ct::i18n::tr("Fixed Dark Value"), darkFixedSpin_);
    fCor->addRow(ui::createDividerLine(paramTabs_));
    updateDarkModeControlStates();
}

void HelicalReconStudioDialog::buildArtifactsTab() {
    auto *body = new QWidget;
    auto *form = new QFormLayout(body);
    form->setContentsMargins(10, 8, 12, 10);
    form->setVerticalSpacing(7);
    form->setHorizontalSpacing(10);
    form->setRowWrapPolicy(QFormLayout::DontWrapRows);
    form->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);
    form->setLabelAlignment(Qt::AlignLeft | Qt::AlignVCenter);
    auto *scroll = ui::wrapScrollableBody(body, paramTabs_);
    scroll->setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    paramTabs_->addTab(scroll, ct::i18n::tr("Artifacts"));

    ringEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Ring Artifact Removal (RAR)"));
    ringMethodCombo_ = makeCbctCombo();
    ringMethodCombo_->addItem(ct::i18n::tr("Projection Stripe Median (Fast)"),
                              static_cast<int>(recon::RingRemovalMethod::ProjectionStripeMedian));
    ringMethodCombo_->addItem(ct::i18n::tr("LEAP Huber-TV Ring Removal"),
                              static_cast<int>(recon::RingRemovalMethod::LeapFastRing));
    ringMethodCombo_->addItem(ct::i18n::tr("Vo Multi-Scale (Unavailable)"),
                              static_cast<int>(recon::RingRemovalMethod::VoMultiScaleReserved));
    ringStrengthSpin_ = makeCbctDblSpin(0.05, 1.0, 0.65, 2, 0.05);
    ringRadiusSpin_ = makeCbctIntSpin(3, 61, 11, QStringLiteral(" px"));

    form->addRow(ringEnableCheck_);
    form->addRow(ct::i18n::tr("RAR Method"), ringMethodCombo_);
    form->addRow(ct::i18n::tr("RAR Strength"), ringStrengthSpin_);
    form->addRow(ct::i18n::tr("Stripe Window"), ringRadiusSpin_);
    form->addRow(ui::createDividerLine(body));

    bhcEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Beam Hardening Correction (BHC)"));
    bhcMethodCombo_ = makeCbctCombo();
    bhcMethodCombo_->addItem(ct::i18n::tr("Single-Material Polynomial"),
                             static_cast<int>(recon::BeamHardeningMethod::SingleMaterialPoly));
    bhcMethodCombo_->addItem(ct::i18n::tr("LEAP Polynomial BHC"),
                             static_cast<int>(recon::BeamHardeningMethod::LeapBHC));
    bhcMethodCombo_->addItem(ct::i18n::tr("Dual-Material Iterative (Unavailable)"),
                             static_cast<int>(recon::BeamHardeningMethod::DualMaterialIterativeReserved));
    bhcC0Spin_ = makeCbctDblSpin(0.0, 5.0, 1.0, 4, 0.05);
    bhcC1Spin_ = makeCbctDblSpin(-5.0, 5.0, 0.0, 4, 0.05);
    bhcC2Spin_ = makeCbctDblSpin(-5.0, 5.0, 0.0, 4, 0.02);

    form->addRow(bhcEnableCheck_);
    form->addRow(ct::i18n::tr("BHC Method"), bhcMethodCombo_);
    form->addRow(ct::i18n::tr("Poly c0 (Linear)"), bhcC0Spin_);
    form->addRow(ct::i18n::tr("Poly c1 (Quadratic)"), bhcC1Spin_);
    form->addRow(ct::i18n::tr("Poly c2 (Cubic)"), bhcC2Spin_);
    form->addRow(ui::createDividerLine(body));

    marEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Metal Artifact Reduction (Phase 2)"));
    marMethodCombo_ = makeCbctCombo();
    marMethodCombo_->addItem(ct::i18n::tr("None"), static_cast<int>(recon::MetalArtifactMethod::None));
    marMethodCombo_->addItem(ct::i18n::tr("NMAR / FS-MAR (Unavailable)"),
                             static_cast<int>(recon::MetalArtifactMethod::NmarReserved));
    marThresholdSpin_ = makeCbctDblSpin(0.005, 2.0, 0.08, 4, 0.01);

    artifactNoticeLabel_ = new QLabel(
        ct::i18n::tr("RAR and Single-Material Polynomial BHC are active in CBCT mode; MAR and iterative methods are reserved for Phase 2."));
    artifactNoticeLabel_->setObjectName(QStringLiteral("PanelNote"));
    artifactNoticeLabel_->setWordWrap(true);

    form->addRow(marEnableCheck_);
    form->addRow(ct::i18n::tr("MAR Method"), marMethodCombo_);
    form->addRow(ct::i18n::tr("Metal Threshold"), marThresholdSpin_);
    form->addRow(artifactNoticeLabel_);

    connect(ringEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(bhcEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(marEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    updateArtifactControlStates();
}

void HelicalReconStudioDialog::updateModalityControlStates() {
    const auto mod = readModalityFromUi();
    const bool isCbct = (mod == recon::ReconModality::ConeBeam);
    const bool isHelical = (mod == recon::ReconModality::Helical);
    const bool isReserved = !isCbct && !isHelical;

    if (cbctGeomPanel_) cbctGeomPanel_->setVisible(isCbct);
    if (helicalGeomPanel_) helicalGeomPanel_->setVisible(isHelical);

    if (modalityNoticeLabel_) {
        if (isCbct) {
            modalityNoticeLabel_->setText(ct::i18n::tr("LLNL/LEAP CBCT FDK · Parker / Half-Fan / RAR / BHC"));
        } else if (isHelical) {
            modalityNoticeLabel_->setText(ct::i18n::tr("Native C++/CUDA Exact Katsevich Helical Engine"));
        } else {
            modalityNoticeLabel_->setText(
                ct::i18n::tr("Unavailable: Fan-Beam and Laminography (CL) are reserved for Phase 2."));
        }
    }
    if (auto *be = recon::createReconBackend(mod, readBackendFromUi()).get(); be && isReserved && telemetryLabel_) {
        telemetryLabel_->setText(ct::i18n::tr("Selected modality is reserved for Phase 2 (Unavailable)."));
    }
}

void HelicalReconStudioDialog::updateDarkModeControlStates() {
    if (!darkModeCombo_) return;
    const auto dm = static_cast<recon::DarkFieldMode>(darkModeCombo_->currentData().toInt());
    if (darkFileEdit_) darkFileEdit_->setEnabled(dm == recon::DarkFieldMode::ExternalFile);
    if (darkBrowseBtn_) darkBrowseBtn_->setEnabled(dm == recon::DarkFieldMode::ExternalFile);
    if (darkFixedSpin_) darkFixedSpin_->setEnabled(dm == recon::DarkFieldMode::FixedScalar);
}

void HelicalReconStudioDialog::updateArtifactControlStates() {
    const bool rOn = ringEnableCheck_ && ringEnableCheck_->isChecked();
    if (ringMethodCombo_) ringMethodCombo_->setEnabled(rOn);
    if (ringStrengthSpin_) ringStrengthSpin_->setEnabled(rOn);
    if (ringRadiusSpin_) ringRadiusSpin_->setEnabled(rOn);

    const bool bOn = bhcEnableCheck_ && bhcEnableCheck_->isChecked();
    if (bhcMethodCombo_) bhcMethodCombo_->setEnabled(bOn);
    if (bhcC0Spin_) bhcC0Spin_->setEnabled(bOn);
    if (bhcC1Spin_) bhcC1Spin_->setEnabled(bOn);
    if (bhcC2Spin_) bhcC2Spin_->setEnabled(bOn);

    const bool mOn = marEnableCheck_ && marEnableCheck_->isChecked();
    if (marMethodCombo_) marMethodCombo_->setEnabled(mOn);
    if (marThresholdSpin_) marThresholdSpin_->setEnabled(mOn);
}

void HelicalReconStudioDialog::onBrowseDarkFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Select External Dark-Field File"),
        inputDirEdit_->text(), ct::i18n::tr("Images / RVCT (*.tif *.tiff *.rvct *.raw *.*)"));
    if (!path.isEmpty() && darkFileEdit_) {
        darkFileEdit_->setText(path);
    }
}

void HelicalReconStudioDialog::onBrowseAnglesCsv() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Import Projection Angles CSV"),
        inputDirEdit_->text(), ct::i18n::tr("CSV Files (*.csv *.txt *.*)"));
    if (path.isEmpty()) return;
    std::vector<double> parsed;
    QString err;
    if (!recon::loadAnglesCsv(path, &parsed, &err)) {
        if (telemetryLabel_) telemetryLabel_->setText(err);
        return;
    }
    loadedAnglesDeg_ = std::move(parsed);
    if (anglesCsvEdit_) anglesCsvEdit_->setText(path);
    if (loadedAnglesDeg_.size() >= 2) {
        startAngleSpin_->setValue(loadedAnglesDeg_.front());
        const double stepEst = std::abs(loadedAnglesDeg_[1] - loadedAnglesDeg_[0]);
        angularSpanSpin_->setValue(std::abs(loadedAnglesDeg_.back() - loadedAnglesDeg_.front()) + stepEst);
    }
    if (telemetryLabel_) {
        telemetryLabel_->setText(ct::i18n::tr("Imported %1 angles from CSV").arg(loadedAnglesDeg_.size()));
    }
}

} // namespace ct::detail
