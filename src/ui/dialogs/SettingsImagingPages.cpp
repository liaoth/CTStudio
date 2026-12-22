#include "ui/dialogs/SettingsDialogInternal.h"
#include "i18n/TranslatorLoader.h"

#include "AppSettings.h"
#include "processing/ImageFilterFramework.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDoubleSpinBox>
#include <QFormLayout>
#include <QLineEdit>
#include <QListWidget>
#include <QMetaProperty>
#include <QSpinBox>
#include <QStackedWidget>
#include <QVBoxLayout>

namespace ct {

using settings_detail::CardBuilder;
using settings_detail::directoryField;
using settings_detail::makeColorPicker;

void SettingsDialog::buildImageProcessingPage() {
    auto applyHex = [this](QPushButton *btn, const QString &hex) { setColorButtonHex(btn, hex); };
    auto *processing = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Image Processing"),
        QCoreApplication::translate(
            "CtStudio",
            "Configure defaults for enhancement, calibration, W/L mapping, FFT filtering, and multi-image fusion."),
        QStringLiteral("wand"));

    CardBuilder enhanceCard(processing, ct::i18n::tr("Enhancement & Display Mapping"), this);
    procApplyRawCheck_ = new QCheckBox(ct::i18n::tr("Apply on raw pixels"), this);
    enhanceCard.addRow(
        ct::i18n::tr("Default filter input source"),
        ct::i18n::tr("When checked, filters run on unmodified original pixels by default; uncheck to stack on current results"),
        procApplyRawCheck_);
    procAutoWlLowSpin_ = new QDoubleSpinBox(this);
    procAutoWlLowSpin_->setRange(0.0, 20.0);
    procAutoWlLowSpin_->setDecimals(2);
    procAutoWlLowSpin_->setSingleStep(0.1);
    procAutoWlLowSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlLowSpin_->setFixedWidth(130);
    enhanceCard.addRow(ct::i18n::tr("Auto W/L low percentile clip"),
                       ct::i18n::tr("Percentage of darkest pixels ignored during automatic window/level stretching"),
                       procAutoWlLowSpin_);
    procAutoWlHighSpin_ = new QDoubleSpinBox(this);
    procAutoWlHighSpin_->setRange(80.0, 100.0);
    procAutoWlHighSpin_->setDecimals(2);
    procAutoWlHighSpin_->setSingleStep(0.1);
    procAutoWlHighSpin_->setSuffix(QStringLiteral(" %"));
    procAutoWlHighSpin_->setFixedWidth(130);
    enhanceCard.addRow(ct::i18n::tr("Auto W/L high percentile clip"),
                       ct::i18n::tr("Percentage of brightest outlier pixels ignored during automatic window/level stretching"),
                       procAutoWlHighSpin_);
    procDefaultGammaSpin_ = new QDoubleSpinBox(this);
    procDefaultGammaSpin_->setRange(0.1, 5.0);
    procDefaultGammaSpin_->setDecimals(2);
    procDefaultGammaSpin_->setSingleStep(0.1);
    procDefaultGammaSpin_->setFixedWidth(130);
    enhanceCard.addRow(ct::i18n::tr("Default Gamma value"),
                       ct::i18n::tr("Initial Gamma curve when opening an image or resetting display mapping"),
                       procDefaultGammaSpin_);
    procHistBinsCombo_ = new QComboBox(this);
    procHistBinsCombo_->setFixedWidth(130);
    procHistBinsCombo_->addItem(ct::i18n::tr("128 bins"), 128);
    procHistBinsCombo_->addItem(ct::i18n::tr("256 bins"), 256);
    procHistBinsCombo_->addItem(ct::i18n::tr("512 bins"), 512);
    enhanceCard.addRow(ct::i18n::tr("Histogram bin count"),
                       ct::i18n::tr("Number of bins used for the intensity histogram in the Window/Level panel"),
                       procHistBinsCombo_);
    procLivePreviewCheck_ = new QCheckBox(ct::i18n::tr("Enable"), this);
    enhanceCard.addRow(ct::i18n::tr("Live filter parameter preview"),
                       ct::i18n::tr("Automatically preview filter and enhancement results while adjusting parameters"),
                       procLivePreviewCheck_);

    CardBuilder advCard(processing, ct::i18n::tr("Calibration, Frequency & Multi-Image Fusion"), this);
    advCard.addFullWidthRow(
        QCoreApplication::translate("CtStudio", "Calibration files"), {},
        directoryField(this, &calibrationDirectory_,
                       QCoreApplication::translate("CtStudio", "Calibration files"), true));
    calibrationDirectory_->setObjectName(QStringLiteral("SettingsCalibrationDirectory"));
    averageMode_ = new QComboBox(this);
    averageMode_->addItems({QCoreApplication::translate("CtStudio", "Mean"),
                            QCoreApplication::translate("CtStudio", "Median"),
                            QCoreApplication::translate("CtStudio", "Trimmed mean")});
    advCard.addRow(QCoreApplication::translate("CtStudio", "Frame averaging"), {}, averageMode_);
    procDefectColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Defect Highlight Color"), applyHex);
    advCard.addRow(ct::i18n::tr("Defect mask highlight color"),
                   ct::i18n::tr("Color used to highlight bad pixels on the canvas when previewing a defect map"),
                   procDefectColorBtn_);
    procDefectOpacitySpin_ = new QSpinBox(this);
    procDefectOpacitySpin_->setRange(10, 100);
    procDefectOpacitySpin_->setSuffix(QStringLiteral(" %"));
    procDefectOpacitySpin_->setFixedWidth(130);
    advCard.addRow(ct::i18n::tr("Defect mask opacity"),
                   ct::i18n::tr("Opacity of the defect highlight overlay drawn over the image"),
                   procDefectOpacitySpin_);
    procFftLogCheck_ = new QCheckBox(ct::i18n::tr("Default to log scale"), this);
    advCard.addRow(ct::i18n::tr("Default FFT spectrum scale"),
                   ct::i18n::tr("Use logarithmic magnitude spectrum by default in FFT filtering to inspect high-frequency noise"),
                   procFftLogCheck_);
    procAlignModeCombo_ = new QComboBox(this);
    procAlignModeCombo_->setFixedWidth(180);
    procAlignModeCombo_->addItem(ct::i18n::tr("Translation"), 0);
    procAlignModeCombo_->addItem(ct::i18n::tr("Rigid"), 1);
    procAlignModeCombo_->addItem(ct::i18n::tr("Affine"), 2);
    advCard.addRow(ct::i18n::tr("Default registration transform"),
                   ct::i18n::tr("Initial geometric transform model for Multi-Image Registration & Fusion"),
                   procAlignModeCombo_);
    processing->addStretch();
}

void SettingsDialog::buildMetrologyAndCrosshairPage() {
    auto applyHex = [this](QPushButton *btn, const QString &hex) { setColorButtonHex(btn, hex); };
    auto *metrology = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Metrology & Crosshair"),
        QCoreApplication::translate(
            "CtStudio",
            "Customize measurement annotation styling, units, precision, edge detection, and crosshair defaults."),
        QStringLiteral("ruler"));

    CardBuilder metStyleCard(metrology, ct::i18n::tr("Measurement Annotation Appearance"), this);
    metColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Measurement Line Color"), applyHex);
    metStyleCard.addRow(ct::i18n::tr("Measurement line color"),
                        ct::i18n::tr("Default stroke color for geometric measurements and annotation borders"), metColorBtn_);
    metSelColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Highlight Color"), applyHex);
    metStyleCard.addRow(ct::i18n::tr("Selection highlight color"),
                        ct::i18n::tr("Accent color used when a measurement item is selected"), metSelColorBtn_);
    metTextColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Label Text Color"), applyHex);
    metStyleCard.addRow(ct::i18n::tr("Label text color"),
                        ct::i18n::tr("Text color inside canvas measurement pill labels"), metTextColorBtn_);
    metBgColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Label Background Color"), applyHex);
    metStyleCard.addRow(ct::i18n::tr("Label background color"),
                        ct::i18n::tr("Background fill color of canvas measurement pill labels"), metBgColorBtn_);
    metLineWidthSpin_ = new QSpinBox(this);
    metLineWidthSpin_->setRange(1, 8);
    metLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    metLineWidthSpin_->setFixedWidth(120);
    metStyleCard.addRow(ct::i18n::tr("Measurement line width"),
                        ct::i18n::tr("Stroke width for line, angle, circle/ellipse, rectangle, and polygon overlays"),
                        metLineWidthSpin_);
    metFontSizeSpin_ = new QSpinBox(this);
    metFontSizeSpin_->setRange(7, 24);
    metFontSizeSpin_->setSuffix(QStringLiteral(" pt"));
    metFontSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(ct::i18n::tr("Annotation font size"),
                        ct::i18n::tr("Display font size for numeric measurement labels on the canvas"), metFontSizeSpin_);
    metOpacitySpin_ = new QSpinBox(this);
    metOpacitySpin_->setRange(15, 100);
    metOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(ct::i18n::tr("Overall measurement opacity"),
                        ct::i18n::tr("Controls opacity of measurement lines and label text"), metOpacitySpin_);
    metBgOpacitySpin_ = new QSpinBox(this);
    metBgOpacitySpin_->setRange(0, 100);
    metBgOpacitySpin_->setSuffix(QStringLiteral(" %"));
    metBgOpacitySpin_->setFixedWidth(120);
    metStyleCard.addRow(ct::i18n::tr("Label background opacity"),
                        ct::i18n::tr("Set to 0% to display only the border and text without background fill"), metBgOpacitySpin_);
    metHandleSizeSpin_ = new QSpinBox(this);
    metHandleSizeSpin_->setRange(3, 10);
    metHandleSizeSpin_->setSuffix(QStringLiteral(" px"));
    metHandleSizeSpin_->setFixedWidth(120);
    metStyleCard.addRow(ct::i18n::tr("Control handle radius"),
                        ct::i18n::tr("Radius of draggable endpoint handles when editing measurements"), metHandleSizeSpin_);

    CardBuilder metUnitCard(metrology, ct::i18n::tr("Units, Precision & Sub-Pixel Edge Detection"), this);
    metUnitCombo_ = new QComboBox(this);
    metUnitCombo_->setFixedWidth(180);
    metUnitCombo_->addItem(ct::i18n::tr("Auto (mm when calibrated, else px)"), 0);
    metUnitCombo_->addItem(ct::i18n::tr("Millimeters (mm)"), 1);
    metUnitCombo_->addItem(ct::i18n::tr("Micrometers (µm)"), 2);
    metUnitCombo_->addItem(ct::i18n::tr("Pixels (px)"), 3);
    metUnitCard.addRow(ct::i18n::tr("Default measurement unit"),
                       ct::i18n::tr("Preferred display unit for geometric length and area readouts"), metUnitCombo_);
    metDecimalsSpin_ = new QSpinBox(this);
    metDecimalsSpin_->setRange(0, 4);
    metDecimalsSpin_->setSuffix(ct::i18n::tr(" decimals"));
    metDecimalsSpin_->setFixedWidth(120);
    metUnitCard.addRow(ct::i18n::tr("Decimal precision"),
                       ct::i18n::tr("Number of decimal places displayed for distances, areas, and angles"), metDecimalsSpin_);
    metShowStatsCheck_ = new QCheckBox(ct::i18n::tr("Show mean μ"), this);
    metUnitCard.addRow(ct::i18n::tr("Include intensity statistics in labels"),
                       ct::i18n::tr("Display regional mean intensity alongside area and profile labels"),
                       metShowStatsCheck_);
    metSpacingSpin_ = new QDoubleSpinBox(this);
    metSpacingSpin_->setRange(0.0, 10.0);
    metSpacingSpin_->setDecimals(5);
    metSpacingSpin_->setSingleStep(0.01);
    metSpacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    metSpacingSpin_->setFixedWidth(150);
    metUnitCard.addRow(ct::i18n::tr("Default physical pixel spacing"),
                       ct::i18n::tr("Fallback pixel spacing when an image file carries no physical calibration"), metSpacingSpin_);
    metEdgeEnabledCheck_ = new QCheckBox(ct::i18n::tr("Enable sub-pixel edge detection"), this);
    metUnitCard.addRow(ct::i18n::tr("Auto edge detection on line measurements"),
                       ct::i18n::tr("Automatically detect dual specimen boundaries and compute exact edge-to-edge distance"),
                       metEdgeEnabledCheck_);
    metEdgeModeCombo_ = new QComboBox(this);
    metEdgeModeCombo_->setFixedWidth(180);
    metEdgeModeCombo_->addItem(ct::i18n::tr("1D Gaussian Derivative Caliper"), 0);
    metEdgeModeCombo_->addItem(ct::i18n::tr("Steger Sub-Pixel Contour"), 1);
    metUnitCard.addRow(ct::i18n::tr("Default edge detection algorithm"),
                       ct::i18n::tr("Sub-pixel edge detector used for newly opened image windows"), metEdgeModeCombo_);
    metEdgeBandSpin_ = new QSpinBox(this);
    metEdgeBandSpin_->setRange(1, 21);
    metEdgeBandSpin_->setSuffix(QStringLiteral(" px"));
    metEdgeBandSpin_->setFixedWidth(120);
    metUnitCard.addRow(ct::i18n::tr("Edge search bandwidth"),
                       ct::i18n::tr("Averaging sampling width perpendicular to the measurement line"), metEdgeBandSpin_);
    metEdgeSigmaSpin_ = new QDoubleSpinBox(this);
    metEdgeSigmaSpin_->setRange(0.5, 5.0);
    metEdgeSigmaSpin_->setDecimals(2);
    metEdgeSigmaSpin_->setSingleStep(0.25);
    metEdgeSigmaSpin_->setFixedWidth(120);
    metUnitCard.addRow(ct::i18n::tr("Smoothing Sigma"),
                       ct::i18n::tr("Gaussian smoothing radius applied prior to gradient computation"), metEdgeSigmaSpin_);
    metEdgeThreshSpin_ = new QDoubleSpinBox(this);
    metEdgeThreshSpin_->setRange(0.05, 0.85);
    metEdgeThreshSpin_->setDecimals(2);
    metEdgeThreshSpin_->setSingleStep(0.05);
    metEdgeThreshSpin_->setFixedWidth(120);
    metUnitCard.addRow(ct::i18n::tr("Gradient threshold ratio"),
                       ct::i18n::tr("Minimum edge response ratio relative to peak gradient"), metEdgeThreshSpin_);
    metEdgePolarityCombo_ = new QComboBox(this);
    metEdgePolarityCombo_->setFixedWidth(180);
    metEdgePolarityCombo_->addItem(ct::i18n::tr("Any polarity"), 0);
    metEdgePolarityCombo_->addItem(ct::i18n::tr("Dark to Bright (Rising)"), 1);
    metEdgePolarityCombo_->addItem(ct::i18n::tr("Bright to Dark (Falling)"), 2);
    metUnitCard.addRow(ct::i18n::tr("Edge polarity filter"),
                       ct::i18n::tr("Filter specimen edges by intensity transition direction"), metEdgePolarityCombo_);

    CardBuilder chCard(metrology, ct::i18n::tr("Image Crosshair Focus"), this);
    chDefaultOnCheck_ = new QCheckBox(ct::i18n::tr("Show by default on new images"), this);
    chCard.addRow(ct::i18n::tr("Enable crosshair by default"),
                  ct::i18n::tr("Automatically show crosshair reference lines when opening a new image"), chDefaultOnCheck_);
    chColorBtn_ = makeColorPicker(this, ct::i18n::tr("Select Crosshair Focus Color"), applyHex);
    chCard.addRow(ct::i18n::tr("Crosshair color"), ct::i18n::tr("Display color of the image crosshair reference lines"),
                  chColorBtn_);
    chLineWidthSpin_ = new QSpinBox(this);
    chLineWidthSpin_->setRange(1, 8);
    chLineWidthSpin_->setSuffix(QStringLiteral(" px"));
    chLineWidthSpin_->setFixedWidth(120);
    chCard.addRow(ct::i18n::tr("Crosshair line width"), ct::i18n::tr("Pixel stroke width of crosshair reference lines"),
                  chLineWidthSpin_);
    chLineStyleCombo_ = new QComboBox(this);
    chLineStyleCombo_->setFixedWidth(160);
    chLineStyleCombo_->addItem(ct::i18n::tr("Solid"), 0);
    chLineStyleCombo_->addItem(ct::i18n::tr("Dashed"), 1);
    chLineStyleCombo_->addItem(ct::i18n::tr("Dash-Dot"), 2);
    chCard.addRow(ct::i18n::tr("Crosshair line style"), ct::i18n::tr("Solid, dashed, or dash-dot line style"),
                  chLineStyleCombo_);
    chOpacitySpin_ = new QSpinBox(this);
    chOpacitySpin_->setRange(15, 100);
    chOpacitySpin_->setSuffix(QStringLiteral(" %"));
    chOpacitySpin_->setFixedWidth(120);
    chCard.addRow(ct::i18n::tr("Crosshair opacity"), ct::i18n::tr("Opacity of crosshair reference lines"),
                  chOpacitySpin_);
    chCenterGapSpin_ = new QSpinBox(this);
    chCenterGapSpin_->setRange(0, 40);
    chCenterGapSpin_->setSuffix(QStringLiteral(" px"));
    chCenterGapSpin_->setFixedWidth(120);
    chCard.addRow(ct::i18n::tr("Center gap radius"),
                  ct::i18n::tr("Leave an open gap around the intersection; 0 draws a full cross"), chCenterGapSpin_);
    chShowCoordsCheck_ = new QCheckBox(ct::i18n::tr("Show (X, Y) coordinates"), this);
    chCard.addRow(ct::i18n::tr("Intersection coordinate label"), ct::i18n::tr("Display current pixel coordinates next to the crosshair focus"),
                  chShowCoordsCheck_);
    metrology->addStretch();
}

void SettingsDialog::buildAlgorithmDefaultsPage() {
    auto *filters = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Algorithm defaults"),
        QCoreApplication::translate("CtStudio", "Initial parameters for new filter sessions."),
        QStringLiteral("filter"));
    algorithmsPageIndex_ = nav_->count() - 1;
    algorithms_ = new QComboBox(this);
    algorithms_->setObjectName(QStringLiteral("AlgorithmDefaults"));
    algorithms_->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    filters->addWidget(algorithms_);
    auto *forms = new QStackedWidget(this);
    filters->addWidget(forms);
    filters->addStretch();
    connect(algorithms_, &QComboBox::currentIndexChanged, forms, &QStackedWidget::setCurrentIndex);

    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || algo->parameterSchema().empty()) continue;
        const auto id = algo->id();
        auto *page = new QWidget(forms);
        auto *form = new QFormLayout(page);
        form->setRowWrapPolicy(QFormLayout::WrapLongRows);
        forms->addWidget(page);
        algorithms_->addItem(ct::i18n::trDynamic(algo->displayName()), id);
        const auto values = AppSettings::instance().filterDefaults(id);
        const auto defaults = algo->defaultParameters();
        QVector<std::function<void(QVariantMap &, bool)>> fields;
        for (const auto &d : algo->parameterSchema()) {
            QWidget *editor = nullptr;
            const auto value = values.value(d.key, d.defaultValue);
            using Kind = proc::ParameterKind;
            if (d.kind == Kind::Enum) {
                auto *box = new QComboBox(page);
                for (int i = 0; i < d.enumLabels.size(); ++i)
                    box->addItem(ct::i18n::trDynamic(d.enumLabels.at(i)),
                                 d.enumValues.value(i, d.enumLabels.at(i)));
                box->setCurrentIndex(qMax(0, box->findData(value)));
                editor = box;
            } else if (d.kind == Kind::Int) {
                auto *spin = new QSpinBox(page);
                spin->setRange(int(d.minValue), int(d.maxValue));
                spin->setSingleStep(qMax(1, int(d.step)));
                spin->setValue(value.toInt());
                editor = spin;
            } else if (d.kind == Kind::Double) {
                auto *spin = new QDoubleSpinBox(page);
                spin->setDecimals(d.decimals);
                spin->setRange(d.minValue, d.maxValue);
                spin->setSingleStep(d.step);
                spin->setValue(value.toDouble());
                editor = spin;
            } else if (d.kind == Kind::Bool) {
                auto *box = new QCheckBox(page);
                box->setChecked(value.toBool());
                editor = box;
            } else {
                editor = new QLineEdit(value.toString(), page);
            }
            editor->setObjectName(id + QLatin1Char('.') + d.key);
            editor->setToolTip(ct::i18n::trDynamic(d.tooltip));
            form->addRow((ct::i18n::trDynamic(d.label) + QLatin1Char(' ') + ct::i18n::trDynamic(d.unit)).trimmed(),
                         editor);
            fields.append([editor, d](QVariantMap &out, bool reset) {
                if (auto *box = qobject_cast<QComboBox *>(editor)) {
                    if (reset) box->setCurrentIndex(qMax(0, box->findData(d.defaultValue)));
                    else out.insert(d.key, box->currentData());
                } else {
                    const auto property = editor->metaObject()->userProperty();
                    if (reset) property.write(editor, d.defaultValue);
                    else out.insert(d.key, property.read(editor));
                }
            });
        }
        QVariantMap initial;
        for (const auto &field : fields) field(initial, false);
        algorithmBindings_.append(
            [fields, id, defaults, initial, saved = values](bool reset) mutable {
                QVariantMap params;
                for (const auto &field : fields) field(params, reset);
                if (reset) return;
                QVariantMap overrides;
                for (auto it = params.cbegin(); it != params.cend(); ++it) {
                    if (it.value() == defaults.value(it.key())) continue;
                    if (saved.contains(it.key()) || initial.value(it.key()) != it.value())
                        overrides.insert(it.key(), it.value());
                }
                if (overrides != saved) {
                    AppSettings::instance().setFilterDefaults(id, overrides);
                    saved = overrides;
                }
                initial = params;
            });
    }
}

} // namespace ct
