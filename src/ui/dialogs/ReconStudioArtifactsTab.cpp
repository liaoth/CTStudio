#include "ui/dialogs/HelicalReconStudioInternal.h"

#include "i18n/TranslatorLoader.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconRouter.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCoreApplication>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QMetaObject>
#include <QPointer>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QThreadPool>

#include <algorithm>
#include <cmath>

namespace ct::detail {
namespace {

QDoubleSpinBox *makeArtDblSpin(double lo, double hi, double val, int dec, double step, const QString &suffix = {}) {
    auto *sp = new QDoubleSpinBox;
    sp->setRange(lo, hi);
    sp->setDecimals(dec);
    sp->setSingleStep(step);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(60);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QSpinBox *makeArtIntSpin(int lo, int hi, int val, const QString &suffix = {}) {
    auto *sp = new QSpinBox;
    sp->setRange(lo, hi);
    sp->setValue(val);
    if (!suffix.isEmpty()) sp->setSuffix(suffix);
    sp->setMinimumWidth(60);
    sp->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return sp;
}

QComboBox *makeArtCombo() {
    auto *cb = new QComboBox;
    cb->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    cb->setMinimumContentsLength(8);
    cb->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    return cb;
}

} // namespace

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

    // -------------------------------------------------------------------------
    // 1) Ring Artifact Removal (RAR)
    // -------------------------------------------------------------------------
    ringEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Ring Artifact Removal (RAR)"));
    ringMethodCombo_ = makeArtCombo();
    ringMethodCombo_->addItem(ct::i18n::tr("Projection Stripe Median (Fast)"),
                              static_cast<int>(recon::RingRemovalMethod::ProjectionStripeMedian));
    ringMethodCombo_->addItem(ct::i18n::tr("LEAP Huber-TV Ring Removal"),
                              static_cast<int>(recon::RingRemovalMethod::LeapFastRing));
    ringMethodCombo_->addItem(ct::i18n::tr("Vo Multi-Scale (Unavailable)"),
                              static_cast<int>(recon::RingRemovalMethod::VoMultiScaleReserved));
    ringStrengthSpin_ = makeArtDblSpin(0.05, 1.0, 0.65, 2, 0.05);
    ringRadiusSpin_ = makeArtIntSpin(3, 61, 11, QStringLiteral(" px"));

    form->addRow(ringEnableCheck_);
    form->addRow(ct::i18n::tr("RAR Method"), ringMethodCombo_);
    form->addRow(ct::i18n::tr("RAR Strength"), ringStrengthSpin_);
    form->addRow(ct::i18n::tr("Stripe Window"), ringRadiusSpin_);
    form->addRow(ui::createDividerLine(body));

    // -------------------------------------------------------------------------
    // 2) Intuitive Beam Hardening Correction (BHC + Auto-BHC + Dual-Material iBHC)
    // -------------------------------------------------------------------------
    bhcEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Beam Hardening Correction (BHC)"));
    bhcMethodCombo_ = makeArtCombo();
    bhcMethodCombo_->addItem(ct::i18n::tr("Single-Material Fast (Recommended)"),
                             static_cast<int>(recon::BeamHardeningMethod::SingleMaterialPoly));
    bhcMethodCombo_->addItem(ct::i18n::tr("Dual-Material Iterative iBHC (LEAP)"),
                             static_cast<int>(recon::BeamHardeningMethod::DualMaterialIterative));

    bhcPresetCombo_ = makeArtCombo();
    bhcPresetCombo_->addItem(ct::i18n::tr("None (0%)"), static_cast<int>(recon::BhcMaterialPreset::None));
    bhcPresetCombo_->addItem(ct::i18n::tr("Plastic / Composite (Mild · 25%)"),
                             static_cast<int>(recon::BhcMaterialPreset::PlasticComposite));
    bhcPresetCombo_->addItem(ct::i18n::tr("Aluminum / Light Alloy (Medium · 50%)"),
                             static_cast<int>(recon::BhcMaterialPreset::AluminumAlloy));
    bhcPresetCombo_->addItem(ct::i18n::tr("Steel / Copper / Dense Metal (Strong · 80%)"),
                             static_cast<int>(recon::BhcMaterialPreset::SteelCopper));
    bhcPresetCombo_->addItem(ct::i18n::tr("Custom"), static_cast<int>(recon::BhcMaterialPreset::Custom));

    bhcStrengthSlider_ = new QSlider(Qt::Horizontal);
    bhcStrengthSlider_->setRange(0, 100);
    bhcStrengthSlider_->setValue(0);
    bhcStrengthSpin_ = makeArtDblSpin(0.0, 100.0, 0.0, 0, 5.0, QStringLiteral(" %"));
    bhcStrengthSpin_->setMaximumWidth(86);

    auto *bhcStrRow = new QHBoxLayout;
    bhcStrRow->setContentsMargins(0, 0, 0, 0);
    bhcStrRow->setSpacing(6);
    bhcStrRow->addWidget(bhcStrengthSlider_, 1);
    bhcStrRow->addWidget(bhcStrengthSpin_);

    bhcAutoEstimateBtn_ = new QPushButton(ct::i18n::tr("Auto-Estimate BHC (Flatten Cupping)"));
    bhcAutoEstimateBtn_->setObjectName(QStringLiteral("BhcAutoEstimateBtn"));
    bhcAutoEstimateBtn_->setAutoDefault(false);
    IconManager::instance().bind(bhcAutoEstimateBtn_, QStringLiteral("wand"), 16);

    bhcHintLabel_ = new QLabel(
        ct::i18n::tr("Increase strength when workpiece center looks darker and outer rim looks brighter (cupping)."));
    bhcHintLabel_->setObjectName(QStringLiteral("PanelNote"));
    bhcHintLabel_->setWordWrap(true);

    // Dual-Material iBHC sub-panel
    bhcDualPanel_ = new QWidget(body);
    auto *df = new QFormLayout(bhcDualPanel_);
    df->setContentsMargins(0, 0, 0, 0);
    df->setVerticalSpacing(6);
    df->setHorizontalSpacing(10);
    bhcDualAutoThreshCheck_ = new QCheckBox(ct::i18n::tr("Auto-Detect High-Density Material"));
    bhcDualAutoThreshCheck_->setChecked(true);
    bhcDualThreshSpin_ = makeArtDblSpin(0.005, 2.0, 0.06, 4, 0.01);
    bhcDualIterSpin_ = makeArtIntSpin(1, 4, 2);
    df->addRow(bhcDualAutoThreshCheck_);
    df->addRow(ct::i18n::tr("High-Density Threshold"), bhcDualThreshSpin_);
    df->addRow(ct::i18n::tr("iBHC Iterations"), bhcDualIterSpin_);

    // Collapsible Expert Polynomial Coefficients (hidden by default!)
    bhcAdvancedToggleBtn_ = new QPushButton(ct::i18n::tr("Show Advanced Polynomial Coefficients"));
    bhcAdvancedToggleBtn_->setObjectName(QStringLiteral("BhcAdvancedToggleBtn"));
    bhcAdvancedToggleBtn_->setAutoDefault(false);
    bhcAdvancedToggleBtn_->setCheckable(true);
    bhcAdvancedToggleBtn_->setChecked(false);

    bhcAdvancedPanel_ = new QWidget(body);
    bhcAdvancedPanel_->setVisible(false);
    auto *af = new QFormLayout(bhcAdvancedPanel_);
    af->setContentsMargins(0, 2, 0, 0);
    af->setVerticalSpacing(6);
    af->setHorizontalSpacing(10);
    bhcC0Spin_ = makeArtDblSpin(0.0, 5.0, 1.0, 4, 0.05);
    bhcC1Spin_ = makeArtDblSpin(-5.0, 5.0, 0.0, 4, 0.02);
    bhcC2Spin_ = makeArtDblSpin(-5.0, 5.0, 0.0, 4, 0.01);
    af->addRow(ct::i18n::tr("Linear Scale (c0)"), bhcC0Spin_);
    af->addRow(ct::i18n::tr("Quadratic Cupping (c1)"), bhcC1Spin_);
    af->addRow(ct::i18n::tr("Cubic High-Thickness (c2)"), bhcC2Spin_);

    form->addRow(bhcEnableCheck_);
    form->addRow(ct::i18n::tr("BHC Method"), bhcMethodCombo_);
    form->addRow(ct::i18n::tr("Material Preset"), bhcPresetCombo_);
    form->addRow(ct::i18n::tr("Correction Strength"), bhcStrRow);
    form->addRow(bhcAutoEstimateBtn_);
    form->addRow(bhcHintLabel_);
    form->addRow(bhcDualPanel_);
    form->addRow(bhcAdvancedToggleBtn_);
    form->addRow(bhcAdvancedPanel_);
    form->addRow(ui::createDividerLine(body));

    // -------------------------------------------------------------------------
    // 3) Metal Artifact Reduction (MAR: FS-MAR / NMAR)
    // -------------------------------------------------------------------------
    marEnableCheck_ = new QCheckBox(ct::i18n::tr("Enable Metal Artifact Reduction (MAR)"));
    marMethodCombo_ = makeArtCombo();
    marMethodCombo_->addItem(ct::i18n::tr("FS-MAR (Frequency-Split · Recommended)"),
                             static_cast<int>(recon::MetalArtifactMethod::FsMar));
    marMethodCombo_->addItem(ct::i18n::tr("NMAR (Normalized MAR)"),
                             static_cast<int>(recon::MetalArtifactMethod::Nmar));

    marAutoThreshCheck_ = new QCheckBox(ct::i18n::tr("Auto-Detect Metal Region"));
    marAutoThreshCheck_->setChecked(true);
    marThresholdSpin_ = makeArtDblSpin(0.005, 2.0, 0.08, 4, 0.01);

    marStrengthSlider_ = new QSlider(Qt::Horizontal);
    marStrengthSlider_->setRange(0, 100);
    marStrengthSlider_->setValue(80);
    marStrengthSpin_ = makeArtDblSpin(0.0, 100.0, 80.0, 0, 5.0, QStringLiteral(" %"));
    marStrengthSpin_->setMaximumWidth(86);
    auto *marStrRow = new QHBoxLayout;
    marStrRow->setContentsMargins(0, 0, 0, 0);
    marStrRow->setSpacing(6);
    marStrRow->addWidget(marStrengthSlider_, 1);
    marStrRow->addWidget(marStrengthSpin_);

    marDilationSpin_ = makeArtIntSpin(0, 4, 2, QStringLiteral(" px"));

    artifactNoticeLabel_ = new QLabel(body);
    artifactNoticeLabel_->setObjectName(QStringLiteral("PanelNote"));
    artifactNoticeLabel_->setWordWrap(true);

    form->addRow(marEnableCheck_);
    form->addRow(ct::i18n::tr("MAR Method"), marMethodCombo_);
    form->addRow(marAutoThreshCheck_);
    form->addRow(ct::i18n::tr("Manual Metal Threshold"), marThresholdSpin_);
    form->addRow(ct::i18n::tr("Streak Suppression"), marStrRow);
    form->addRow(ct::i18n::tr("Metal Edge Guard"), marDilationSpin_);
    form->addRow(artifactNoticeLabel_);

    // Wire interactive BHC / MAR synchronization
    connect(ringEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(bhcEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(bhcMethodCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this,
            &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(bhcDualAutoThreshCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(marEnableCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);
    connect(marAutoThreshCheck_, &QCheckBox::toggled, this, &HelicalReconStudioDialog::updateArtifactControlStates);

    connect(bhcAdvancedToggleBtn_, &QPushButton::toggled, this, [this](bool on) {
        if (bhcAdvancedPanel_) bhcAdvancedPanel_->setVisible(on);
        if (bhcAdvancedToggleBtn_) {
            bhcAdvancedToggleBtn_->setText(on ? ct::i18n::tr("Hide Advanced Polynomial Coefficients")
                                              : ct::i18n::tr("Show Advanced Polynomial Coefficients"));
        }
    });

    auto syncPolyFromStrength = [this](double strengthPct) {
        double coeffs[3] = {1.0, 0.0, 0.0};
        recon::bhcStrengthToPolyCoeffs(strengthPct, coeffs);
        const QSignalBlocker b0(bhcC0Spin_), b1(bhcC1Spin_), b2(bhcC2Spin_);
        bhcC0Spin_->setValue(coeffs[0]);
        bhcC1Spin_->setValue(coeffs[1]);
        bhcC2Spin_->setValue(coeffs[2]);
    };

    connect(bhcPresetCombo_, QOverload<int>::of(&QComboBox::currentIndexChanged), this, [this, syncPolyFromStrength]() {
        if (syncingUi_) return;
        const auto preset = static_cast<recon::BhcMaterialPreset>(bhcPresetCombo_->currentData().toInt());
        if (preset == recon::BhcMaterialPreset::Custom) return;
        const double s = recon::bhcPresetDefaultStrengthPct(preset);
        const QSignalBlocker bs(bhcStrengthSlider_), bp(bhcStrengthSpin_);
        bhcStrengthSlider_->setValue(static_cast<int>(std::llround(s)));
        bhcStrengthSpin_->setValue(s);
        syncPolyFromStrength(s);
    });

    connect(bhcStrengthSlider_, &QSlider::valueChanged, this, [this, syncPolyFromStrength](int val) {
        if (syncingUi_) return;
        const QSignalBlocker bp(bhcStrengthSpin_);
        bhcStrengthSpin_->setValue(static_cast<double>(val));
        syncPolyFromStrength(static_cast<double>(val));
    });
    connect(bhcStrengthSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this,
            [this, syncPolyFromStrength](double val) {
                if (syncingUi_) return;
                const QSignalBlocker bs(bhcStrengthSlider_);
                bhcStrengthSlider_->setValue(static_cast<int>(std::llround(val)));
                syncPolyFromStrength(val);
            });

    auto onPolyEdited = [this]() {
        if (syncingUi_) return;
        const double coeffs[3] = {bhcC0Spin_->value(), bhcC1Spin_->value(), bhcC2Spin_->value()};
        const double est = recon::bhcPolyCoeffsToStrengthPct(coeffs);
        const QSignalBlocker bp(bhcPresetCombo_), bs(bhcStrengthSlider_), bsp(bhcStrengthSpin_);
        bhcPresetCombo_->setCurrentIndex(bhcPresetCombo_->findData(static_cast<int>(recon::BhcMaterialPreset::Custom)));
        bhcStrengthSlider_->setValue(static_cast<int>(std::llround(est)));
        bhcStrengthSpin_->setValue(est);
    };
    connect(bhcC0Spin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, onPolyEdited);
    connect(bhcC1Spin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, onPolyEdited);
    connect(bhcC2Spin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, onPolyEdited);

    connect(marStrengthSlider_, &QSlider::valueChanged, this, [this](int val) {
        if (syncingUi_) return;
        const QSignalBlocker bp(marStrengthSpin_);
        marStrengthSpin_->setValue(static_cast<double>(val));
    });
    connect(marStrengthSpin_, QOverload<double>::of(&QDoubleSpinBox::valueChanged), this, [this](double val) {
        if (syncingUi_) return;
        const QSignalBlocker bs(marStrengthSlider_);
        marStrengthSlider_->setValue(static_cast<int>(std::llround(val)));
    });

    connect(bhcAutoEstimateBtn_, &QPushButton::clicked, this, &HelicalReconStudioDialog::onRunAutoBhc);
    updateArtifactControlStates();
}

void HelicalReconStudioDialog::readArtifactsFromUi(recon::ArtifactPipelineOptions *art) const {
    if (!art) return;
    if (ringEnableCheck_) {
        art->ring.enabled = ringEnableCheck_->isChecked();
        art->ring.method = static_cast<recon::RingRemovalMethod>(ringMethodCombo_->currentData().toInt());
        art->ring.strength = ringStrengthSpin_->value();
        art->ring.radiusPx = ringRadiusSpin_->value();
    }
    if (bhcEnableCheck_) {
        art->bhc.enabled = bhcEnableCheck_->isChecked();
        art->bhc.method = static_cast<recon::BeamHardeningMethod>(bhcMethodCombo_->currentData().toInt());
        art->bhc.preset = static_cast<recon::BhcMaterialPreset>(bhcPresetCombo_->currentData().toInt());
        art->bhc.strengthPct = bhcStrengthSpin_->value();
        art->bhc.polyCoeffs[0] = bhcC0Spin_->value();
        art->bhc.polyCoeffs[1] = bhcC1Spin_->value();
        art->bhc.polyCoeffs[2] = bhcC2Spin_->value();
        art->bhc.dualAutoThreshold = bhcDualAutoThreshCheck_->isChecked();
        art->bhc.dualHighDensityThreshold = bhcDualThreshSpin_->value();
        art->bhc.dualIterations = bhcDualIterSpin_->value();
    }
    if (marEnableCheck_) {
        art->mar.enabled = marEnableCheck_->isChecked();
        art->mar.method = static_cast<recon::MetalArtifactMethod>(marMethodCombo_->currentData().toInt());
        art->mar.autoThreshold = marAutoThreshCheck_->isChecked();
        art->mar.metalThreshold = marThresholdSpin_->value();
        art->mar.strengthPct = marStrengthSpin_->value();
        art->mar.dilationPx = marDilationSpin_->value();
    }
}

void HelicalReconStudioDialog::applyArtifactsToUi(const recon::ArtifactPipelineOptions &art) {
    if (ringEnableCheck_) {
        ringEnableCheck_->setChecked(art.ring.enabled);
        ringMethodCombo_->setCurrentIndex(ringMethodCombo_->findData(static_cast<int>(art.ring.method)));
        ringStrengthSpin_->setValue(art.ring.strength);
        ringRadiusSpin_->setValue(art.ring.radiusPx);
    }
    if (bhcEnableCheck_) {
        bhcEnableCheck_->setChecked(art.bhc.enabled);
        bhcMethodCombo_->setCurrentIndex(bhcMethodCombo_->findData(static_cast<int>(art.bhc.method)));
        bhcPresetCombo_->setCurrentIndex(bhcPresetCombo_->findData(static_cast<int>(art.bhc.preset)));
        bhcStrengthSlider_->setValue(static_cast<int>(std::llround(art.bhc.strengthPct)));
        bhcStrengthSpin_->setValue(art.bhc.strengthPct);
        bhcC0Spin_->setValue(art.bhc.polyCoeffs[0]);
        bhcC1Spin_->setValue(art.bhc.polyCoeffs[1]);
        bhcC2Spin_->setValue(art.bhc.polyCoeffs[2]);
        bhcDualAutoThreshCheck_->setChecked(art.bhc.dualAutoThreshold);
        bhcDualThreshSpin_->setValue(art.bhc.dualHighDensityThreshold);
        bhcDualIterSpin_->setValue(art.bhc.dualIterations);
    }
    if (marEnableCheck_) {
        marEnableCheck_->setChecked(art.mar.enabled);
        const int mIdx = marMethodCombo_->findData(static_cast<int>(art.mar.method));
        if (mIdx >= 0) marMethodCombo_->setCurrentIndex(mIdx);
        marAutoThreshCheck_->setChecked(art.mar.autoThreshold);
        marThresholdSpin_->setValue(art.mar.metalThreshold);
        marStrengthSlider_->setValue(static_cast<int>(std::llround(art.mar.strengthPct)));
        marStrengthSpin_->setValue(art.mar.strengthPct);
        marDilationSpin_->setValue(art.mar.dilationPx);
    }
}

void HelicalReconStudioDialog::updateArtifactControlStates() {
    const bool isHelical = (readModalityFromUi() == recon::ReconModality::Helical);
    const bool rOn = ringEnableCheck_ && ringEnableCheck_->isChecked();
    if (ringMethodCombo_) ringMethodCombo_->setEnabled(rOn);
    if (ringStrengthSpin_) ringStrengthSpin_->setEnabled(rOn);
    if (ringRadiusSpin_) ringRadiusSpin_->setEnabled(rOn);

    const bool bOn = bhcEnableCheck_ && bhcEnableCheck_->isChecked();
    const bool bDual = bhcMethodCombo_ &&
                       static_cast<recon::BeamHardeningMethod>(bhcMethodCombo_->currentData().toInt()) ==
                           recon::BeamHardeningMethod::DualMaterialIterative;
    if (bhcMethodCombo_) bhcMethodCombo_->setEnabled(bOn);
    if (bhcPresetCombo_) bhcPresetCombo_->setEnabled(bOn);
    if (bhcStrengthSlider_) bhcStrengthSlider_->setEnabled(bOn);
    if (bhcStrengthSpin_) bhcStrengthSpin_->setEnabled(bOn);
    if (bhcAutoEstimateBtn_) bhcAutoEstimateBtn_->setEnabled(!busy_ && scanInfo_.valid);
    if (bhcDualPanel_) bhcDualPanel_->setVisible(bDual);
    if (bhcDualAutoThreshCheck_) bhcDualAutoThreshCheck_->setEnabled(bOn && bDual);
    if (bhcDualThreshSpin_) bhcDualThreshSpin_->setEnabled(bOn && bDual && !bhcDualAutoThreshCheck_->isChecked());
    if (bhcDualIterSpin_) bhcDualIterSpin_->setEnabled(bOn && bDual);
    if (bhcC0Spin_) bhcC0Spin_->setEnabled(bOn);
    if (bhcC1Spin_) bhcC1Spin_->setEnabled(bOn);
    if (bhcC2Spin_) bhcC2Spin_->setEnabled(bOn);

    const bool mOn = marEnableCheck_ && marEnableCheck_->isChecked();
    if (marMethodCombo_) marMethodCombo_->setEnabled(mOn);
    if (marAutoThreshCheck_) marAutoThreshCheck_->setEnabled(mOn);
    if (marThresholdSpin_) marThresholdSpin_->setEnabled(mOn && (!marAutoThreshCheck_ || !marAutoThreshCheck_->isChecked()));
    if (marStrengthSlider_) marStrengthSlider_->setEnabled(mOn);
    if (marStrengthSpin_) marStrengthSpin_->setEnabled(mOn);
    if (marDilationSpin_) marDilationSpin_->setEnabled(mOn);

    if (artifactNoticeLabel_) {
        if (isHelical) {
            artifactNoticeLabel_->setText(
                ct::i18n::tr("Helical supports Stripe Median RAR and Single-Material BHC; iBHC and FS-MAR/NMAR are available for CBCT, Fan-Beam, and CL."));
        } else {
            artifactNoticeLabel_->setText(
                ct::i18n::tr("RAR, Single/Dual-Material BHC (with Auto-BHC), and FS-MAR/NMAR are active for CBCT, Fan-Beam, and CL."));
        }
    }
}

void HelicalReconStudioDialog::onRunAutoBhc() {
    if (busy_ || !scanInfo_.valid) return;
    cancelFlag_ = std::make_shared<std::atomic<bool>>(false);
    setBusyState(true, ct::i18n::tr("Auto-Estimating BHC..."));
    progressBar_->setRange(0, 0);
    telemetryLabel_->setText(ct::i18n::tr("Evaluating radial cupping across candidate BHC strengths..."));

    const auto info = scanInfo_;
    const auto geom = readGeometryFromUi();
    const auto roi = readRoiFromUi();
    const auto dfSnap = darkFlatCache_;
    const double zMm = previewZSpin_->value();
    const auto profile = readHardwareProfile();
    const auto reqBackend = readBackendFromUi();
    auto cancel = cancelFlag_;
    auto alive = dialogAlive_;
    QPointer<HelicalReconStudioDialog> self(this);

    QThreadPool::globalInstance()->start([request=offlineRequest(), alive, self, info, geom, roi, dfCache = dfSnap, zMm, profile, reqBackend, cancel]() mutable {
        recon::AutoBhcEstimateResult res;
        QString dfErr;
        const bool isSinogram = (geom.modality == recon::ReconModality::FanBeam &&
                                 geom.fanInputLayout == recon::FanInputLayout::SingleSinogram2D);
        recon::ReconComputeLease compute(false);
        if (!request(compute, dfErr, nullptr) ||
            (!isSinogram && !recon::ensureDarkFlatFields(info, geom, &dfCache, &dfErr))) {
            res.errorText = dfErr;
        } else {
            res = recon::estimateAutoBhcStrength(info, geom, roi, dfCache.darkPixels, dfCache.airPixels,
                                                 zMm, profile, reqBackend, cancel.get());
        }
        QCoreApplication *app = QCoreApplication::instance();
        if (!app || !alive || !alive->load()) return;
        QMetaObject::invokeMethod(
            app,
            [alive, self, res]() {
                if (!alive || !alive->load() || !self) return;
                self->progressBar_->setRange(0, 100);
                self->progressBar_->setValue(100);
                if (!res.ok) {
                    if (self->finishIfCanceled()) return;
                    self->setBusyState(false, ct::i18n::tr("Auto-BHC Failed"));
                    self->telemetryLabel_->setText(res.errorText);
                    return;
                }
                self->syncingUi_ = true;
                self->bhcEnableCheck_->setChecked(true);
                self->bhcPresetCombo_->setCurrentIndex(
                    self->bhcPresetCombo_->findData(static_cast<int>(recon::BhcMaterialPreset::Custom)));
                self->bhcStrengthSlider_->setValue(static_cast<int>(std::llround(res.bestStrengthPct)));
                self->bhcStrengthSpin_->setValue(res.bestStrengthPct);
                self->bhcC0Spin_->setValue(res.polyCoeffs[0]);
                self->bhcC1Spin_->setValue(res.polyCoeffs[1]);
                self->bhcC2Spin_->setValue(res.polyCoeffs[2]);
                self->syncingUi_ = false;
                self->updateArtifactControlStates();
                self->bhcHintLabel_->setText(res.summary);
                self->telemetryLabel_->setText(res.summary);
                self->setBusyState(false, ct::i18n::tr("Auto-BHC Ready"));
            },
            Qt::QueuedConnection);
    });
}

} // namespace ct::detail
