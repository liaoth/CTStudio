#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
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
    modalityCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    modalityCombo_->setMinimumContentsLength(12);
    modalityCombo_->setMinimumWidth(135);
    modalityCombo_->setMaximumWidth(280);
    modalityCombo_->addItem(ct::i18n::tr("Cone-Beam (CBCT · LEAP)"),
                            static_cast<int>(recon::ReconModality::ConeBeam));
    modalityCombo_->addItem(ct::i18n::tr("Helical (Native Katsevich)"),
                            static_cast<int>(recon::ReconModality::Helical));
    modalityCombo_->addItem(ct::i18n::tr("Fan-Beam 2D / Multi-Slice (LEAP)"),
                            static_cast<int>(recon::ReconModality::FanBeam));
    modalityCombo_->addItem(ct::i18n::tr("Laminography CL (LEAP Modular)"),
                            static_cast<int>(recon::ReconModality::Laminography));

    auto *beLbl = new QLabel(ct::i18n::tr("Backend"), bar);
    beLbl->setObjectName(QStringLiteral("PanelField"));
    backendCombo_ = makeCbctCombo();
    backendCombo_->setObjectName(QStringLiteral("HelicalReconBackendCombo"));
    backendCombo_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    backendCombo_->setMinimumContentsLength(10);
    backendCombo_->setMinimumWidth(115);
    backendCombo_->setMaximumWidth(220);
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
    row->addWidget(modalityCombo_, 2);
    row->addWidget(beLbl);
    row->addWidget(backendCombo_, 1);
    row->addWidget(modalityNoticeLabel_, 2);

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

void HelicalReconStudioDialog::buildFanClGeometrySections(QFormLayout *fGeom) {
    // Fan-Beam specific controls
    fanGeomPanel_ = new QWidget(paramTabs_);
    auto *ff = new QFormLayout(fanGeomPanel_);
    ff->setContentsMargins(0, 0, 0, 0);
    ff->setVerticalSpacing(7);
    ff->setHorizontalSpacing(10);
    ff->setRowWrapPolicy(QFormLayout::DontWrapRows);
    ff->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    fanDetectorTypeCombo_ = makeCbctCombo();
    fanDetectorTypeCombo_->addItem(ct::i18n::tr("Flat Detector"), static_cast<int>(recon::FanDetectorType::Flat));
    fanDetectorTypeCombo_->addItem(ct::i18n::tr("Curved Detector"), static_cast<int>(recon::FanDetectorType::Curved));

    fanInputLayoutCombo_ = makeCbctCombo();
    fanInputLayoutCombo_->addItem(ct::i18n::tr("Multi-Frame Projection Sequence"),
                                  static_cast<int>(recon::FanInputLayout::MultiFrameSequence));
    fanInputLayoutCombo_->addItem(ct::i18n::tr("Single 2D Sinogram (Angles x Cols)"),
                                  static_cast<int>(recon::FanInputLayout::SingleSinogram2D));

    fanOpenSinogramBtn_ = new QPushButton(ct::i18n::tr("Open 2D Sinogram File"));
    fanOpenSinogramBtn_->setAutoDefault(false);
    IconManager::instance().bind(fanOpenSinogramBtn_, QStringLiteral("folder_open"), 16);
    connect(fanOpenSinogramBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseSinogramFile);

    ff->addRow(ct::i18n::tr("Fan Detector Type"), fanDetectorTypeCombo_);
    ff->addRow(ct::i18n::tr("Fan Input Format"), fanInputLayoutCombo_);
    ff->addRow(fanOpenSinogramBtn_);
    fGeom->addRow(fanGeomPanel_);

    // Laminography (CL / Modular-Beam) specific controls
    clGeomPanel_ = new QWidget(paramTabs_);
    auto *lf = new QFormLayout(clGeomPanel_);
    lf->setContentsMargins(0, 0, 0, 0);
    lf->setVerticalSpacing(7);
    lf->setHorizontalSpacing(10);
    lf->setRowWrapPolicy(QFormLayout::DontWrapRows);
    lf->setFieldGrowthPolicy(QFormLayout::ExpandingFieldsGrow);

    clTrajectoryCombo_ = makeCbctCombo();
    clTrajectoryCombo_->addItem(ct::i18n::tr("Rotary Tilted CL (Recommended)"),
                                static_cast<int>(recon::ClTrajectoryMode::RotaryTilted));
    clTrajectoryCombo_->addItem(ct::i18n::tr("Planar Circular CL"),
                                static_cast<int>(recon::ClTrajectoryMode::PlanarCircular));
    clTrajectoryCombo_->addItem(ct::i18n::tr("Custom Modular Poses (poses.csv)"),
                                static_cast<int>(recon::ClTrajectoryMode::CustomModularPoses));

    clTiltSpin_ = makeCbctDblSpin(5.0, 85.0, 30.0, 1, 1.0, QStringLiteral(" deg"));

    clAlgorithmCombo_ = makeCbctCombo();
    clAlgorithmCombo_->addItem(ct::i18n::tr("Fast FBP-CL"), static_cast<int>(recon::ClReconAlgorithm::Fbp));
    clAlgorithmCombo_->addItem(ct::i18n::tr("Iterative OS-SART + TV (Low Crosstalk)"),
                               static_cast<int>(recon::ClReconAlgorithm::OsSartTv));

    clIterationsSpin_ = makeCbctIntSpin(1, 60, 8);
    clTvSpin_ = makeCbctDblSpin(0.0, 0.5, 0.02, 3, 0.005);

    clPosesCsvEdit_ = new QLineEdit;
    clPosesCsvEdit_->setPlaceholderText(ct::i18n::tr("Optional 12-col poses.csv (src, det, uVec, vVec)"));
    clPosesCsvBrowseBtn_ = new QPushButton(ct::i18n::tr("Import"));
    clPosesCsvBrowseBtn_->setAutoDefault(false);
    IconManager::instance().bind(clPosesCsvBrowseBtn_, QStringLiteral("folder_open"), 16);
    connect(clPosesCsvBrowseBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onBrowseModularPosesCsv);
    auto *poseRow = new QHBoxLayout;
    poseRow->setContentsMargins(0, 0, 0, 0);
    poseRow->setSpacing(4);
    poseRow->addWidget(clPosesCsvEdit_, 1);
    poseRow->addWidget(clPosesCsvBrowseBtn_);

    lf->addRow(ct::i18n::tr("CL Scan Geometry"), clTrajectoryCombo_);
    lf->addRow(ct::i18n::tr("CL Tilt Angle"), clTiltSpin_);
    lf->addRow(ct::i18n::tr("CL Algorithm"), clAlgorithmCombo_);
    lf->addRow(ct::i18n::tr("Iterative Steps"), clIterationsSpin_);
    lf->addRow(ct::i18n::tr("TV Regularization"), clTvSpin_);
    lf->addRow(ct::i18n::tr("Modular Poses CSV"), poseRow);
    fGeom->addRow(clGeomPanel_);

    connect(clTrajectoryCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateModalityControlStates);
    connect(clAlgorithmCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateModalityControlStates);
}

void HelicalReconStudioDialog::readFanClGeometryFromUi(recon::ReconGeometry *g) const {
    if (!g) return;
    if (fanDetectorTypeCombo_) {
        g->fanDetectorType = static_cast<recon::FanDetectorType>(fanDetectorTypeCombo_->currentData().toInt());
    }
    if (fanInputLayoutCombo_) {
        g->fanInputLayout = static_cast<recon::FanInputLayout>(fanInputLayoutCombo_->currentData().toInt());
    }
    if (clTrajectoryCombo_) {
        g->clTrajectoryMode = static_cast<recon::ClTrajectoryMode>(clTrajectoryCombo_->currentData().toInt());
    }
    if (clTiltSpin_) g->clTiltAngleDeg = clTiltSpin_->value();
    if (clAlgorithmCombo_) {
        g->clAlgorithm = static_cast<recon::ClReconAlgorithm>(clAlgorithmCombo_->currentData().toInt());
    }
    if (clIterationsSpin_) g->clIterations = clIterationsSpin_->value();
    if (clTvSpin_) g->clTvStrength = clTvSpin_->value();
    if (clPosesCsvEdit_) g->modularPosesCsvPath = clPosesCsvEdit_->text().trimmed();
    g->modularPoses = loadedModularPoses_;
}

void HelicalReconStudioDialog::applyFanClGeometryToUi(const recon::ReconGeometry &g) {
    if (fanDetectorTypeCombo_) {
        fanDetectorTypeCombo_->setCurrentIndex(fanDetectorTypeCombo_->findData(static_cast<int>(g.fanDetectorType)));
    }
    if (fanInputLayoutCombo_) {
        fanInputLayoutCombo_->setCurrentIndex(fanInputLayoutCombo_->findData(static_cast<int>(g.fanInputLayout)));
    }
    if (clTrajectoryCombo_) {
        clTrajectoryCombo_->setCurrentIndex(clTrajectoryCombo_->findData(static_cast<int>(g.clTrajectoryMode)));
    }
    if (clTiltSpin_) clTiltSpin_->setValue(g.clTiltAngleDeg);
    if (clAlgorithmCombo_) {
        clAlgorithmCombo_->setCurrentIndex(clAlgorithmCombo_->findData(static_cast<int>(g.clAlgorithm)));
    }
    if (clIterationsSpin_) clIterationsSpin_->setValue(g.clIterations);
    if (clTvSpin_) clTvSpin_->setValue(g.clTvStrength);
    if (clPosesCsvEdit_) clPosesCsvEdit_->setText(g.modularPosesCsvPath);
    loadedModularPoses_ = g.modularPoses;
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

void HelicalReconStudioDialog::updateModalityControlStates() {
    const auto mod = readModalityFromUi();
    const bool isCbct = (mod == recon::ReconModality::ConeBeam);
    const bool isHelical = (mod == recon::ReconModality::Helical);
    const bool isFan = (mod == recon::ReconModality::FanBeam);
    const bool isCl = (mod == recon::ReconModality::Laminography);

    if (cbctGeomPanel_) cbctGeomPanel_->setVisible(isCbct || isFan || isCl);
    if (fanGeomPanel_) fanGeomPanel_->setVisible(isFan);
    if (clGeomPanel_) clGeomPanel_->setVisible(isCl);
    if (helicalGeomPanel_) helicalGeomPanel_->setVisible(isHelical);

    if (isCl && clTrajectoryCombo_ && clAlgorithmCombo_) {
        const auto traj = static_cast<recon::ClTrajectoryMode>(clTrajectoryCombo_->currentData().toInt());
        const bool isCustom = (traj == recon::ClTrajectoryMode::CustomModularPoses);
        if (clTiltSpin_) clTiltSpin_->setEnabled(!isCustom);
        if (clPosesCsvEdit_) clPosesCsvEdit_->setEnabled(isCustom);
        if (clPosesCsvBrowseBtn_) clPosesCsvBrowseBtn_->setEnabled(isCustom);

        const auto alg = static_cast<recon::ClReconAlgorithm>(clAlgorithmCombo_->currentData().toInt());
        const bool isIter = (alg == recon::ClReconAlgorithm::OsSartTv);
        if (clIterationsSpin_) clIterationsSpin_->setEnabled(isIter);
        if (clTvSpin_) clTvSpin_->setEnabled(isIter);
    }

    if (modalityNoticeLabel_) {
        if (isCbct) {
            modalityNoticeLabel_->setText(ct::i18n::tr("LLNL/LEAP CBCT FDK · Parker / Half-Fan / RAR / BHC / MAR"));
        } else if (isHelical) {
            modalityNoticeLabel_->setText(ct::i18n::tr("Native C++/CUDA Exact Katsevich Helical · RAR / BHC"));
        } else if (isFan) {
            modalityNoticeLabel_->setText(ct::i18n::tr("LLNL/LEAP Fan-Beam · Flat or Curved · Sequence or 2D Sinogram"));
        } else {
            modalityNoticeLabel_->setText(ct::i18n::tr("LLNL/LEAP Laminography CL · Fast FBP-CL or Iterative OS-SART + TV"));
        }
    }
    updateArtifactControlStates();
    updateV1ArchiveFieldLocks();
}

void HelicalReconStudioDialog::updateV1ArchiveFieldLocks() {
    const bool lockHw = scanInfo_.valid && scanInfo_.isSessionV1Archive;
    const bool en = !lockHw;
    for (QWidget *w : std::initializer_list<QWidget *>{
             sodSpin_, sddSpin_, pixelSizeSpin_, totalFramesSpin_, detRowsSpin_, detColsSpin_,
             rotDirCombo_, vFlipCheck_, detTiltSpin_, startAngleSpin_, angularSpanSpin_,
             anglesCsvEdit_, anglesCsvBrowseBtn_, offsetScanCheck_,
             pitchSpin_, turnsSpin_, projsPerTurnSpin_, helicalDirCombo_,
             rawForceBinaryCheck_, rawHeaderBytesSpin_, rawPixelTypeCombo_, rawBigEndianCheck_,
             darkModeCombo_, airModeCombo_, airDriftCheck_, airBorderSpin_}) {
        if (w) w->setEnabled(en);
    }
    if (modalityCombo_) modalityCombo_->setEnabled(!busy_ && en);
    if (lockHw) {
        for (QWidget *w : std::initializer_list<QWidget *>{
                 darkFileEdit_, darkBrowseBtn_, darkFixedSpin_,
                 airStartSpin_, airEndSpin_, airFileEdit_, airBrowseBtn_, airFixedSpin_}) {
            if (w) w->setEnabled(false);
        }
    } else {
        updateDarkModeControlStates();
        updateAirModeControlStates();
    }
}

void HelicalReconStudioDialog::updateDarkModeControlStates() {
    if (!darkModeCombo_) return;
    const bool lockHw = scanInfo_.valid && scanInfo_.isSessionV1Archive;
    const auto dm = static_cast<recon::DarkFieldMode>(darkModeCombo_->currentData().toInt());
    if (darkFileEdit_) darkFileEdit_->setEnabled(!lockHw && dm == recon::DarkFieldMode::ExternalFile);
    if (darkBrowseBtn_) darkBrowseBtn_->setEnabled(!lockHw && dm == recon::DarkFieldMode::ExternalFile);
    if (darkFixedSpin_) darkFixedSpin_->setEnabled(!lockHw && dm == recon::DarkFieldMode::FixedScalar);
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

void HelicalReconStudioDialog::onBrowseSinogramFile() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Open 2D Fan-Beam Sinogram File"),
        inputDirEdit_->text(), ct::i18n::tr("Sinogram Files (*.tif *.tiff *.raw *.bin *.img *.*)"));
    if (path.isEmpty()) return;
    setModality(recon::ReconModality::FanBeam);
    if (fanInputLayoutCombo_) {
        fanInputLayoutCombo_->setCurrentIndex(
            fanInputLayoutCombo_->findData(static_cast<int>(recon::FanInputLayout::SingleSinogram2D)));
    }
    loadDirectory(path);
}

void HelicalReconStudioDialog::onBrowseModularPosesCsv() {
    const QString path = QFileDialog::getOpenFileName(
        this, ct::i18n::tr("Import CL Modular Poses CSV"),
        inputDirEdit_->text(), ct::i18n::tr("CSV Files (*.csv *.txt *.*)"));
    if (path.isEmpty()) return;
    std::vector<recon::ModularViewPose> poses;
    QString err;
    if (!recon::loadModularPosesCsv(path, &poses, &err)) {
        if (telemetryLabel_) telemetryLabel_->setText(err);
        return;
    }
    loadedModularPoses_ = std::move(poses);
    if (clPosesCsvEdit_) clPosesCsvEdit_->setText(path);
    if (clTrajectoryCombo_) {
        clTrajectoryCombo_->setCurrentIndex(
            clTrajectoryCombo_->findData(static_cast<int>(recon::ClTrajectoryMode::CustomModularPoses)));
    }
    if (telemetryLabel_) {
        telemetryLabel_->setText(ct::i18n::tr("Imported %1 CL view poses from CSV").arg(loadedModularPoses_.size()));
    }
}

void HelicalReconStudioDialog::updateCenterPolicyUi() {
    if (!centerPolicyCombo_) return;
    const auto policy = static_cast<recon::ReconCenterPolicy>(centerPolicyCombo_->currentData().toInt());
    const bool direct = (policy == recon::ReconCenterPolicy::AcquisitionGeometryDirect);
    const bool allowSearch = (policy == recon::ReconCenterPolicy::AutoCalibrate);
    for (QWidget *w : std::initializer_list<QWidget *>{
             corUseProjInitCheck_, corCoarseHalfSpin_, corCoarseStepSpin_,
             corFineHalfSpin_, corFineStepSpin_, corBinCombo_}) {
        if (w) w->setEnabled(allowSearch);
    }
    if (corSpin_) corSpin_->setEnabled(!direct);
    if (vCenterSpin_) vCenterSpin_->setEnabled(!direct);
    for (QPushButton *b : corNudgeBtns_) {
        if (b) b->setEnabled(!direct);
    }
    if (autoCorBtn_) autoCorBtn_->setEnabled(!busy_ && isLoadedInputMatchingCurrentDir() && !direct);
    if (corResultLabel_) {
        if (direct) {
            corResultLabel_->setText(ct::i18n::tr("Acquisition Geometry Direct: image search disabled (u/v locked)."));
        } else if (!allowSearch) {
            corResultLabel_->setText(ct::i18n::tr("Manual fixed u/v mode (no image search)."));
        } else if (lastCorCandidates_.empty()) {
            corResultLabel_->setText(ct::i18n::tr("Enter COR manually or run One-Click COR."));
        }
    }
    if (direct && scanInfo_.valid) {
        double u = 0.0, v = 0.0;
        recon::CorCenterSource src = recon::CorCenterSource::LockedManual;
        QString note, err;
        if (recon::resolveAcquisitionDirectCenter(scanInfo_.acquisitionGeometry, readGeometryFromUi(), &u, &v, &src, &note, &err)) {
            syncingUi_ = true;
            corSpin_->setValue(u);
            if (vCenterSpin_) vCenterSpin_->setValue(v);
            syncingUi_ = false;
            if (centerSourceLabel_) {
                centerSourceLabel_->setText(note);
                centerSourceLabel_->setToolTip(note);
            }
        } else if (centerSourceLabel_) {
            centerSourceLabel_->setText(err);
            centerSourceLabel_->setToolTip(err);
        }
    } else if (centerSourceLabel_) {
        const double u = corSpin_ ? corSpin_->value() : 0.0;
        const double v = vCenterSpin_ ? vCenterSpin_->value() : 0.0;
        const QString txt =
            direct ? ct::i18n::tr("Acquisition Geometry Direct (load scan with raw size + ROI)")
                   : ct::i18n::tr("%1 · u=%2 px, v=%3 px")
                         .arg(allowSearch ? ct::i18n::tr("Auto Image Calibration") : ct::i18n::tr("Manual Fixed"))
                         .arg(u, 0, 'f', 2).arg(v, 0, 'f', 2);
        centerSourceLabel_->setText(txt);
        centerSourceLabel_->setToolTip(txt);
    }
}

} // namespace ct::detail
