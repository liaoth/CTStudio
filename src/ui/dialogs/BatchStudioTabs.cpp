#include "BatchStudioInternal.h"
#include "AppSettings.h"
#include "ui/components/ImageCanvas.h"
#include "ui/theme/IconManager.h"
#include "ui/windows/ImageWindow.h"

#include <QDesktopServices>
#include <QDialogButtonBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QInputDialog>
#include <QScrollArea>
#include <QSignalBlocker>
#include <QThread>
#include <QUrl>
#include <QVBoxLayout>
#include <algorithm>

namespace ct::detail {
using namespace proc;

void BatchStudioDialog::updateCombinePanels() {
    const auto c = Combine(combine->currentIndex());
    if (regBox) regBox->setVisible(c == Combine::Register);
    if (stitchBox) stitchBox->setVisible(c == Combine::Stitch);
    if (hdrBox) hdrBox->setVisible(c == Combine::Hdr);
}


void BatchStudioDialog::types() {
    auto id = type->currentData().toInt();
    type->clear();
    type->addItem(ct::i18n::tr("Source"), -1);
    for (int i = 0; i < 9; ++i)
        if (io::ImageCodecRegistry::supports(ext->currentText(), io::RawPixelType(i)))
            type->addItem(io::pixelInfo(io::RawPixelType(i)).name, i);
    type->setCurrentIndex(qMax(0, type->findData(id)));
    const QString e = ext->currentText().toLower();
    const bool isDcm = (e == QStringLiteral("dcm") || e == QStringLiteral("ima") || e == QStringLiteral("dicom"));
    if (deidentifyCheck)
        deidentifyCheck->setEnabled(isDcm);
}


void BatchStudioDialog::parameters() {
    auto *item = steps->currentItem();
    if (!item) return;
    const QString algId = item->data(Qt::UserRole).toString();
    auto values = item->data(Qt::UserRole + 1).toMap();

    if (algId == QStringLiteral("display.map")) {
        QDialog dialog(this);
        dialog.setWindowTitle(item->text());
        auto *layout = new QFormLayout(&dialog);
        auto *autoBox = new QCheckBox;
        autoBox->setChecked(values.value(QStringLiteral("autoRange"), true).toBool());
        auto *wcSpin = new QDoubleSpinBox;
        wcSpin->setRange(-1e9, 1e9);
        wcSpin->setDecimals(2);
        wcSpin->setValue(values.value(QStringLiteral("windowCenter"), 32768.0).toDouble());
        auto *wwSpin = new QDoubleSpinBox;
        wwSpin->setRange(1e-6, 1e9);
        wwSpin->setDecimals(2);
        wwSpin->setValue(values.value(QStringLiteral("windowWidth"), 65535.0).toDouble());
        auto *gammaSpin = new QDoubleSpinBox;
        gammaSpin->setRange(0.1, 5.0);
        gammaSpin->setSingleStep(0.1);
        gammaSpin->setDecimals(2);
        gammaSpin->setValue(values.value(QStringLiteral("gamma"), 1.0).toDouble());
        auto *invBox = new QCheckBox;
        invBox->setChecked(values.value(QStringLiteral("invert"), false).toBool());
        auto *lutCombo = new QComboBox;
        const QStringList luts = {"none", "hot", "jet", "bone", "viridis", "inferno", "turbo", "plasma", "magma", "cool"};
        for (const auto &l : luts) lutCombo->addItem(l, l);
        lutCombo->setCurrentIndex(qMax(0, lutCombo->findData(values.value(QStringLiteral("pseudocolor"), QStringLiteral("none")).toString())));

        layout->addRow(ct::i18n::tr("Auto range (min..max)"), autoBox);
        layout->addRow(ct::i18n::tr("Window center (L)"), wcSpin);
        layout->addRow(ct::i18n::tr("Window width (W)"), wwSpin);
        layout->addRow(ct::i18n::tr("Gamma"), gammaSpin);
        layout->addRow(ct::i18n::tr("Invert"), invBox);
        layout->addRow(ct::i18n::tr("Pseudocolor LUT"), lutCombo);
        auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
        layout->addRow(buttons);
        connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
        connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
        if (dialog.exec()) {
            values[QStringLiteral("autoRange")] = autoBox->isChecked();
            values[QStringLiteral("windowCenter")] = wcSpin->value();
            values[QStringLiteral("windowWidth")] = wwSpin->value();
            values[QStringLiteral("gamma")] = gammaSpin->value();
            values[QStringLiteral("invert")] = invBox->isChecked();
            values[QStringLiteral("pseudocolor")] = lutCombo->currentData().toString();
            item->setData(Qt::UserRole + 1, values);
            schedulePreview();
        }
        return;
    }

    auto alg = ImageFilterRegistry::instance().find(algId);
    if (!alg) return;
    QDialog dialog(this);
    dialog.setWindowTitle(item->text());
    auto *body = new QWidget;
    auto *layout = new QFormLayout(body);
    auto *scroll = new QScrollArea;
    scroll->setWidgetResizable(true);
    scroll->setWidget(body);
    auto *root = new QVBoxLayout(&dialog);
    root->addWidget(scroll);
    dialog.resize(460, 500);
    for (auto &d : alg->parameterSchema()) {
        auto key = d.key;
        auto v = values.value(key, d.defaultValue);
        QWidget *widget = nullptr;
        if (d.kind == ParameterKind::Bool) {
            auto *box = new QCheckBox;
            box->setChecked(v.toBool());
            widget = box;
            connect(box, &QCheckBox::toggled, &dialog, [&, key](bool b) { values[key] = b; });
        } else if (d.kind == ParameterKind::Enum) {
            auto *box = new QComboBox;
            widget = box;
            for (int j = 0; j < d.enumLabels.size(); ++j)
                box->addItem(ct::i18n::trDynamic(d.enumLabels[j]), d.enumValues.value(j, d.enumLabels[j]));
            box->setCurrentIndex(qMax(0, box->findData(v.toString())));
            connect(box, &QComboBox::currentIndexChanged, &dialog,
                    [&, key, box] { values[key] = box->currentData(); });
        } else if (d.kind == ParameterKind::FilePath) {
            auto *edit = new QLineEdit(v.toString());
            widget = edit;
            connect(edit, &QLineEdit::textChanged, &dialog, [&, key](QString s) { values[key] = s; });
            auto *action = edit->addAction(IconManager::instance().icon("folder_open", 16),
                                           QLineEdit::TrailingPosition);
            connect(action, &QAction::triggered, &dialog, [edit] {
                auto file = QFileDialog::getOpenFileName(edit);
                if (!file.isEmpty()) edit->setText(file);
            });
        } else {
            auto *box = new QDoubleSpinBox;
            widget = box;
            box->setDecimals(d.kind == ParameterKind::Int ? 0 : d.decimals);
            box->setRange(d.minValue, d.maxValue);
            box->setSingleStep(d.step);
            box->setValue(v.toDouble());
            connect(box, &QDoubleSpinBox::valueChanged, &dialog, [&, key](double n) { values[key] = n; });
        }
        widget->setToolTip(ct::i18n::trDynamic(d.tooltip));
        layout->addRow(ct::i18n::trDynamic(d.label), widget);
    }
    auto *buttons = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel);
    root->addWidget(buttons);
    connect(buttons, &QDialogButtonBox::accepted, &dialog, &QDialog::accept);
    connect(buttons, &QDialogButtonBox::rejected, &dialog, &QDialog::reject);
    if (dialog.exec()) {
        item->setData(Qt::UserRole + 1, values);
        schedulePreview();
    }
}


BatchProcessingPlan BatchStudioDialog::plan(bool collect) const {
    BatchProcessingPlan p;
    if (collect) {
        for (int i = 0; i < files->count(); ++i) {
            auto *item = files->item(i);
            if (item->checkState() != Qt::Checked) continue;
            const QString filePath = itemPath(item);
            p.inputs << filePath;
            auto name = item->data(Qt::UserRole).toString();
            if (!name.isEmpty()) p.groups.insert(filePath, name);
        }
    }
    p.directory = dest->text();
    p.extension = ext->currentText();
    p.target = type->currentData().toInt();
    p.prefix = prefix->text();
    p.suffix = suffix->text();
    p.quality = quality->value();
    p.mapping = Mapping(mapping->currentIndex());
    p.backend = ProcessingBackend(backend->currentIndex());
    p.low = low->text().toDouble();
    p.high = high->text().toDouble();
    p.workers = threads->value();
    p.memoryBudgetPercent = memBudgetSpin ? memBudgetSpin->value() : 75;
    p.roi = region();
    p.outOfBounds = OutOfBoundsMode(oobMode->currentIndex());
    p.clip = (p.outOfBounds == OutOfBoundsMode::Clip);
    p.cropLast = after->isChecked();
    p.groupRegions = groupRegions;
    p.bigEndian = big->isChecked();
    p.forceRawInput = forceRawCheck->isChecked();
    p.createJobFolder = createJobFolderCheck->isChecked();
    p.preserveDirectoryStructure = preserveDirCheck->isChecked();
    p.addSequenceNumber = addSeqNumCheck->isChecked();
    p.deidentifyDicom = deidentifyCheck->isChecked();
    p.strictCudaVerify = strictVerifyCheck->isChecked();
    p.verifyPixels = verifyPixelsCheck && verifyPixelsCheck->isChecked();
    p.raw = {rw->value(), rh->value(), io::RawPixelType(rawType->currentIndex()), rawBig->isChecked(),
             offset->value()};
    p.combine = Combine(combine->currentIndex());
    p.groupSize = groupSize->value();
    p.groupPattern = rule->text();
    p.firstZ = z0->value();
    p.lastZ = z1->value();
    p.split = split->isChecked();
    if (relative->isChecked()) p.proportionalBase = reference;
    p.manualGeometry = manual->isChecked();
    const auto parts = spacing->text().split(',');
    for (int i = 0; i < 3; ++i) p.spacing[i] = parts.value(i).toDouble();
    for (auto &part : weights->text().split(',', Qt::SkipEmptyParts))
        p.exposures.push_back(part.toDouble());
    p.stitchMode = stitch->currentIndex();
    p.stitchBlendMode = stitchBlendCombo->currentIndex();
    p.columns = cols->value();
    p.stitchOverlapRatio = stitchOverlapSpin->value() * 0.01;
    p.stitchGainComp = stitchGainCheck->isChecked();
    p.stitchUseManualStep = stitchManualCheck->isChecked();
    p.stitchManualStepX = stitchStepXSpin->value();
    p.stitchManualStepY = stitchStepYSpin->value();
    p.window = window->value();
    p.fixedReferencePath = regFixedEdit->text().trimmed();
    p.regTransform = regTransformCombo->currentIndex();
    p.regMetric = regMetricCombo->currentIndex();
    p.regMaxIterations = regItersSpin->value();
    p.regPyramidLevels = regLevelsSpin->value();
    p.regOutputMode = regOutputCombo->currentIndex();
    p.hdrMode = hdrModeCombo->currentIndex();
    p.hdrToneCurve = hdrToneCombo->currentIndex();
    p.hdrDarkFloor = hdrDarkSpin->value();
    p.hdrSatCeil = hdrSatSpin->value();
    p.hdrToneGamma = hdrGammaSpin->value();
    p.recipe.name = QStringLiteral("Batch");
    for (int i = 0; i < steps->count(); ++i) {
        auto *s = steps->item(i);
        p.recipe.steps.push_back({s->data(Qt::UserRole).toString(), s->text(),
                                  s->data(Qt::UserRole + 1).toMap(), s->checkState() == Qt::Checked});
    }
    return p;
}


void BatchStudioDialog::applyPlanToUi(const BatchProcessingPlan &p, bool replaceInputs) {
    if (replaceInputs) {
        clear();
        steps->clear();
    }
    if (!p.directory.isEmpty()) dest->setText(p.directory);
    if (ext->findText(p.extension) >= 0) ext->setCurrentText(p.extension);
    type->setCurrentIndex(qMax(0, type->findData(p.target)));
    mapping->setCurrentIndex(std::clamp(int(p.mapping), 0, 3));
    backend->setCurrentIndex(std::clamp(int(p.backend), 0, 2));
    prefix->setText(p.prefix);
    suffix->setText(p.suffix);
    quality->setValue(std::clamp(p.quality, 1, 100));
    low->setText(QString::number(p.low, 'g', 17));
    high->setText(QString::number(p.high, 'g', 17));
    threads->setValue(std::clamp(p.workers, 0, threads->maximum()));
    if (memBudgetSpin) memBudgetSpin->setValue(std::clamp(p.memoryBudgetPercent, 10, 90));
    setRegion(p.roi);
    oobMode->setCurrentIndex(int(p.effectiveOutOfBoundsMode()));
    after->setChecked(p.cropLast);
    groupRegions = p.groupRegions;
    big->setChecked(p.bigEndian);
    forceRawCheck->setChecked(p.forceRawInput);
    createJobFolderCheck->setChecked(p.createJobFolder);
    preserveDirCheck->setChecked(p.preserveDirectoryStructure);
    addSeqNumCheck->setChecked(p.addSequenceNumber);
    deidentifyCheck->setChecked(p.deidentifyDicom);
    strictVerifyCheck->setChecked(p.strictCudaVerify);
    if (verifyPixelsCheck) verifyPixelsCheck->setChecked(p.verifyPixels);
    if (p.raw.width > 0) rw->setValue(p.raw.width);
    if (p.raw.height > 0) rh->setValue(p.raw.height);
    offset->setValue(std::max(0, p.raw.headerBytes));
    rawType->setCurrentIndex(std::clamp(int(p.raw.pixelType), 0, 8));
    rawBig->setChecked(p.raw.bigEndian);
    combine->setCurrentIndex(std::clamp(int(p.combine), 0, 7));
    groupSize->setValue(std::max(0, p.groupSize));
    rule->setText(p.groupPattern);
    z0->setValue(std::max(0, p.firstZ));
    z1->setValue(p.lastZ);
    split->setChecked(p.split);
    reference = p.proportionalBase;
    relative->setChecked(!reference.isEmpty());
    manual->setChecked(p.manualGeometry);
    QStringList parts;
    for (double n : p.spacing) parts << QString::number(n, 'g', 17);
    spacing->setText(parts.join(QStringLiteral(", ")));
    parts.clear();
    for (double n : p.exposures) parts << QString::number(n, 'g', 17);
    weights->setText(parts.join(QStringLiteral(", ")));
    stitch->setCurrentIndex(std::clamp(p.stitchMode, 0, 4));
    stitchBlendCombo->setCurrentIndex(std::clamp(p.stitchBlendMode, 0, 1));
    cols->setValue(std::clamp(p.columns, 1, 200));
    stitchOverlapSpin->setValue(std::clamp(p.stitchOverlapRatio * 100.0, 5.0, 80.0));
    stitchGainCheck->setChecked(p.stitchGainComp);
    stitchManualCheck->setChecked(p.stitchUseManualStep);
    stitchStepXSpin->setValue(p.stitchManualStepX);
    stitchStepYSpin->setValue(p.stitchManualStepY);
    window->setValue(std::clamp(p.window, 1, 256));
    regFixedEdit->setText(p.fixedReferencePath);
    regTransformCombo->setCurrentIndex(std::clamp(p.regTransform, 0, 3));
    regMetricCombo->setCurrentIndex(std::clamp(p.regMetric, 0, 1));
    regItersSpin->setValue(std::clamp(p.regMaxIterations, 10, 1000));
    regLevelsSpin->setValue(std::clamp(p.regPyramidLevels, 1, 5));
    regOutputCombo->setCurrentIndex(std::clamp(p.regOutputMode, 0, 3));
    hdrModeCombo->setCurrentIndex(std::clamp(p.hdrMode, 0, 1));
    hdrToneCombo->setCurrentIndex(std::clamp(p.hdrToneCurve, 0, 3));
    hdrDarkSpin->setValue(std::clamp(p.hdrDarkFloor, 0.0, 0.5));
    hdrSatSpin->setValue(std::clamp(p.hdrSatCeil, 0.5, 1.0));
    hdrGammaSpin->setValue(std::clamp(p.hdrToneGamma, 0.2, 4.0));
    for (const auto &s : p.recipe.steps) addStep(s);
    if (!p.inputs.isEmpty()) append(p.inputs, p.groups);
    updateCombinePanels();
}


void BatchStudioDialog::buildParameterTabs() {
    auto &settings = AppSettings::instance();
    // Tab 0: Convert
    auto *output = page(ct::i18n::tr("Convert"));
    deidentifyCheck = new QCheckBox(ct::i18n::tr("DICOM de-identification"));
    ext->addItems(io::ImageCodecRegistry::extensions());
    ext->setCurrentText(QStringLiteral("tif"));
    connect(ext, &QComboBox::currentIndexChanged, this, [this] { types(); });
    types();
    type->setCurrentIndex(0);
    output->addRow(ct::i18n::tr("Output Format"), ext);
    output->addRow(ct::i18n::tr("Pixel type"), type);
    mapping->addItems({ct::i18n::tr("Shared range"), ct::i18n::tr("Per slice"),
                       ct::i18n::tr("Custom Range"), ct::i18n::tr("Round and clamp")});
    output->addRow(ct::i18n::tr("Mapping"), mapping);
    output->addRow(ct::i18n::tr("Low / High"), line({low, high}));
    auto updateMappingInputs = [this] {
        low->setEnabled(mapping->currentIndex() == 2);
        high->setEnabled(low->isEnabled());
    };
    connect(mapping, &QComboBox::currentIndexChanged, this, updateMappingInputs);
    updateMappingInputs();

    output->addRow(histWidget);
    convStatsLabel->setWordWrap(true);
    output->addRow(convStatsLabel);
    output->addRow(button(ct::i18n::tr("Analyze conversion (histogram && error)"),
                          [this] { analyzeConversion(); }));

    auto *note = new QLabel(ct::i18n::tr("Reducing bit depth is not strictly reversible. A mapping report is saved."));
    note->setWordWrap(true);
    output->addRow(note);
    output->addRow(ct::i18n::tr("Prefix / suffix"), line({prefix, suffix}));
    output->addRow(ct::i18n::tr("JPEG quality"), quality = spin(95, 1, 100));
    output->addRow(createJobFolderCheck = new QCheckBox(ct::i18n::tr("Create timestamped job folder")));
    createJobFolderCheck->setChecked(true);
    output->addRow(preserveDirCheck = new QCheckBox(ct::i18n::tr("Preserve source directory structure")));
    output->addRow(addSeqNumCheck = new QCheckBox(ct::i18n::tr("Add sequence number prefix")));
    output->addRow(deidentifyCheck);
    output->addRow(big = new QCheckBox(ct::i18n::tr("Big-endian RAW output")));

    output->addRow(forceRawCheck = new QCheckBox(ct::i18n::tr("Custom RAW mode (e.g. .rvct / .bin)")));
    output->addRow(ct::i18n::tr("RAW input W / H"),
                   line({rw = spin(settings.lastRawWidth(), 1),
                         rh = spin(settings.lastRawHeight(), 1),
                         button(ct::i18n::tr("Detect"), [this] { runSmartDetectRaw(); })}));
    for (int i = 0; i < 9; ++i)
        rawType->addItem(io::pixelInfo(io::RawPixelType(i)).name);
    rawType->setCurrentIndex(settings.lastRawPixelType());
    output->addRow(ct::i18n::tr("RAW input type"), rawType);
    output->addRow(ct::i18n::tr("Header Offset Bytes"),
                   offset = spin(settings.lastRawHeaderBytes(), 0, INT_MAX));
    output->addRow(rawBig = new QCheckBox(ct::i18n::tr("Big-endian RAW input")));
    rawBig->setChecked(settings.lastRawBigEndian());

    // Tab 1: Crop
    auto *crop = page(ct::i18n::tr("Crop"));
    auto *hint = new QLabel(ct::i18n::tr("Enable 'Draw ROI' below the preview window to drag a crop box directly on the image."));
    hint->setWordWrap(true);
    crop->addRow(hint);
    crop->addRow(QStringLiteral("X / Y"), line({x = spin(), y = spin()}));
    crop->addRow(ct::i18n::tr("W / H"), line({w = spin(), h = spin()}));
    crop->addRow(ct::i18n::tr("Z range"), line({z0 = spin(), z1 = spin(-1, -1)}));
    z1->setSpecialValueText(ct::i18n::tr("End"));
    oobMode->addItems({ct::i18n::tr("Reject out-of-bounds (default)"),
                       ct::i18n::tr("Auto-clip to image bounds"),
                       ct::i18n::tr("Skip out-of-bounds files")});
    crop->addRow(ct::i18n::tr("Out-of-bounds"), oobMode);
    crop->addRow(button(ct::i18n::tr("Pre-check out-of-bounds files"),
                        [this] { checkOutOfBoundsFiles(); }));
    crop->addRow(after = new QCheckBox(ct::i18n::tr("Crop after filters")));
    crop->addRow(relative = new QCheckBox(ct::i18n::tr("Scale with image size")));
    connect(relative, &QCheckBox::toggled, this, [this](bool on) {
        if (on && previewWin && previewWin->canvas())
            reference = previewWin->canvas()->imageSize();
    });
    crop->addRow(button(ct::i18n::tr("Set ROI for selected group"), [this] {
        if (auto *item = files->currentItem()) {
            auto group = item->data(Qt::UserRole).toString();
            if (!group.isEmpty())
                groupRegions[group] = region();
            else
                status->setText(ct::i18n::tr("Assign a manual group first"));
        }
    }));
    crop->addRow(button(ct::i18n::tr("Reset crops"), [this] {
        setRegion({});
        groupRegions.clear();
    }));
    for (auto *box : {x, y, w, h}) {
        connect(box, &QSpinBox::valueChanged, this, [this] { syncRoiToPreviewWindow(); });
    }

    // Tab 2: Filters
    auto *alg = page(ct::i18n::tr("Filters"));
    filters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto addFilterItem = [&](const QString &iconName, const QString &label, const QString &id) {
        const int row = filters->count();
        filters->addItem(IconManager::instance().icon(iconName, 16), label, id);
        filters->setItemData(row, iconName, Qt::UserRole + 10);
    };
    for (auto &a : ImageFilterRegistry::instance().all()) {
        if (!a->isTemporalMultiFrame()) {
            addFilterItem(a->iconName(), ct::i18n::trDynamic(a->displayName()), a->id());
        }
    }
    addFilterItem(QStringLiteral("arrow_reset"), ct::i18n::tr("Rotate 90°"), QStringLiteral("rotate90"));
    addFilterItem(QStringLiteral("color"),
                  ct::i18n::tr("Display Mapping (W/L, Gamma, Pseudocolor)"),
                  QStringLiteral("display.map"));
    connect(&IconManager::instance(), &IconManager::iconsChanged, this, [this] {
        for (int r = 0; r < filters->count(); ++r) {
            const QString ic = filters->itemData(r, Qt::UserRole + 10).toString();
            if (!ic.isEmpty()) filters->setItemIcon(r, IconManager::instance().icon(ic, 16));
        }
    });
    alg->addRow(filters);
    alg->addRow(line({button(ct::i18n::tr("Add step"),
                             [this] {
                                 auto id = filters->currentData().toString();
                                 QVariantMap values;
                                 if (id == QStringLiteral("display.map")) {
                                     values[QStringLiteral("autoRange")] = true;
                                     values[QStringLiteral("windowCenter")] = 32768.0;
                                     values[QStringLiteral("windowWidth")] = 65535.0;
                                     values[QStringLiteral("gamma")] = 1.0;
                                     values[QStringLiteral("invert")] = false;
                                     values[QStringLiteral("pseudocolor")] = QStringLiteral("none");
                                 } else {
                                     auto a = ImageFilterRegistry::instance().find(id);
                                     values = a ? a->defaultParameters() : QVariantMap{};
                                     auto defaults = AppSettings::instance().filterDefaults(id);
                                     for (auto it = defaults.cbegin(); it != defaults.cend(); ++it)
                                         values[it.key()] = it.value();
                                 }
                                 addStep({id, filters->currentText(), values});
                                 schedulePreview();
                             }),
                      button(ct::i18n::tr("Import recipe"), [this] {
                          auto path = QFileDialog::getOpenFileName(this, {}, {}, QStringLiteral("JSON (*.json)"));
                          ProcessingRecipePreset recipe;
                          QString error;
                          if (!path.isEmpty() && ProcessingPresetStore::instance().importRecipeFromFile(
                                                     path, &recipe, &error)) {
                              for (auto &s : recipe.steps) addStep(s);
                              schedulePreview();
                          } else {
                              status->setText(error);
                          }
                      })}));
    steps->setDragDropMode(QAbstractItemView::InternalMove);
    steps->setMinimumHeight(130);
    alg->addRow(steps);
    connect(steps, &QListWidget::itemDoubleClicked, this, [this] { parameters(); });
    connect(steps, &QListWidget::itemChanged, this, [this](QListWidgetItem *) { schedulePreview(); });
    alg->addRow(line({button(ct::i18n::tr("Parameters"), [this] { parameters(); }),
                      button(ct::i18n::tr("Remove"), [this] {
                          delete steps->takeItem(steps->currentRow());
                          schedulePreview();
                      })}));
    alg->addRow(new QLabel(ct::i18n::tr("Drag to reorder. Uncheck to skip.")));

    // Tab 3: Series & Multi-Image (Registration / Stitching / HDR full options!)
    auto *series = page(ct::i18n::tr("Series"));
    combine->addItems({ct::i18n::tr("Separate"),
                       ct::i18n::tr("Merge volume"),
                       ct::i18n::tr("Average"),
                       ct::i18n::tr("Sliding average"),
                       ct::i18n::tr("Recursive"),
                       ct::i18n::tr("Stitch"),
                       ct::i18n::tr("HDR fusion"),
                       ct::i18n::tr("Register (ITK)")});
    series->addRow(ct::i18n::tr("Processing Mode"), combine);
    series->addRow(split = new QCheckBox(ct::i18n::tr("Read all slices")));
    series->addRow(ct::i18n::tr("Group size"), groupSize = spin());
    groupSize->setSpecialValueText(ct::i18n::tr("Automatic (by folder/series)"));
    series->addRow(ct::i18n::tr("Filename regex"), rule);
    series->addRow(manual = new QCheckBox(ct::i18n::tr("Use identity axes and zero origin")));
    series->addRow(ct::i18n::tr("Spacing XYZ (mm)"), spacing);
    series->addRow(ct::i18n::tr("Sliding window"), window = spin(4, 1, 256));

    // Registration sub-panel
    regBox = new QGroupBox(ct::i18n::tr("ITK Registration Options"));
    auto *rf = new QFormLayout(regBox);
    regFixedEdit->setPlaceholderText(ct::i18n::tr("Empty = align to 1st image of each group"));
    rf->addRow(ct::i18n::tr("Fixed reference"),
               line({regFixedEdit,
                     button(ct::i18n::tr("Browse"), [this] {
                         auto f = QFileDialog::getOpenFileName(this, ct::i18n::tr("Select fixed reference"));
                         if (!f.isEmpty()) regFixedEdit->setText(f);
                     }),
                     button(ct::i18n::tr("Clear"), [this] { regFixedEdit->clear(); })}));
    regTransformCombo->addItems({ct::i18n::tr("Translation 2D"),
                                 ct::i18n::tr("Rigid Euler 2D"),
                                 ct::i18n::tr("Affine 2D"),
                                 ct::i18n::tr("B-Spline Deformable")});
    regTransformCombo->setCurrentIndex(1);
    rf->addRow(ct::i18n::tr("Transform"), regTransformCombo);
    regMetricCombo->addItems({ct::i18n::tr("Mattes Mutual Info"),
                              ct::i18n::tr("Mean Squares")});
    rf->addRow(ct::i18n::tr("Metric"), regMetricCombo);
    regItersSpin = spin(120, 10, 1000);
    regLevelsSpin = spin(3, 1, 5);
    rf->addRow(ct::i18n::tr("Iterations / Levels"), line({regItersSpin, regLevelsSpin}));
    regOutputCombo->addItems({ct::i18n::tr("Aligned image"),
                              ct::i18n::tr("Absolute difference"),
                              ct::i18n::tr("Checkerboard"),
                              ct::i18n::tr("Red-Cyan overlay (RGB)")});
    rf->addRow(ct::i18n::tr("Output type"), regOutputCombo);
    series->addRow(regBox);

    // Stitching sub-panel
    stitchBox = new QGroupBox(ct::i18n::tr("Batch Stitching Options"));
    auto *sf = new QFormLayout(stitchBox);
    stitch->addItems({ct::i18n::tr("16-bit Horizontal"),
                      ct::i18n::tr("16-bit Vertical"),
                      ct::i18n::tr("16-bit Grid"),
                      ct::i18n::tr("OpenCV Scans"),
                      ct::i18n::tr("OpenCV Panorama")});
    sf->addRow(ct::i18n::tr("Layout mode"), stitch);
    stitchBlendCombo->addItems({ct::i18n::tr("Feather blend"),
                                ct::i18n::tr("Multi-band Laplacian")});
    stitchBlendCombo->setCurrentIndex(1);
    sf->addRow(ct::i18n::tr("Blend mode"), stitchBlendCombo);
    cols = spin(2, 1, 200);
    stitchOverlapSpin = new QDoubleSpinBox;
    stitchOverlapSpin->setRange(5.0, 80.0);
    stitchOverlapSpin->setValue(25.0);
    stitchOverlapSpin->setSuffix(QStringLiteral(" %"));
    sf->addRow(ct::i18n::tr("Grid cols / Overlap"), line({cols, stitchOverlapSpin}));
    stitchGainCheck = new QCheckBox(ct::i18n::tr("Exposure / gain compensation"));
    stitchGainCheck->setChecked(true);
    sf->addRow(stitchGainCheck);
    stitchManualCheck = new QCheckBox(ct::i18n::tr("Use manual stage step (px)"));
    sf->addRow(stitchManualCheck);
    stitchStepXSpin = spin(0, -100000, 100000);
    stitchStepYSpin = spin(0, -100000, 100000);
    sf->addRow(ct::i18n::tr("Step X / Y (px)"), line({stitchStepXSpin, stitchStepYSpin}));
    series->addRow(stitchBox);

    // HDR sub-panel
    hdrBox = new QGroupBox(ct::i18n::tr("Batch HDR Fusion Options"));
    auto *hf = new QFormLayout(hdrBox);
    hdrModeCombo->addItems({ct::i18n::tr("Industrial 16-bit Linear"),
                            ct::i18n::tr("Mertens Exposure Fusion")});
    hf->addRow(ct::i18n::tr("Fusion mode"), hdrModeCombo);
    hdrToneCombo->addItems({ct::i18n::tr("Linear"),
                            ct::i18n::tr("Log compress"),
                            ct::i18n::tr("Reinhard"),
                            ct::i18n::tr("Drago")});
    hdrToneCombo->setCurrentIndex(1);
    hf->addRow(ct::i18n::tr("Tone curve"), hdrToneCombo);
    weights->setPlaceholderText(ct::i18n::tr("Empty = auto 1, 2, 4… or enter comma list"));
    hf->addRow(ct::i18n::tr("Exposures"), weights);
    hdrDarkSpin = new QDoubleSpinBox;
    hdrDarkSpin->setRange(0.0, 0.5);
    hdrDarkSpin->setDecimals(3);
    hdrDarkSpin->setSingleStep(0.01);
    hdrDarkSpin->setValue(0.02);
    hdrSatSpin = new QDoubleSpinBox;
    hdrSatSpin->setRange(0.5, 1.0);
    hdrSatSpin->setDecimals(3);
    hdrSatSpin->setSingleStep(0.01);
    hdrSatSpin->setValue(0.96);
    hdrGammaSpin = new QDoubleSpinBox;
    hdrGammaSpin->setRange(0.2, 4.0);
    hdrGammaSpin->setDecimals(2);
    hdrGammaSpin->setSingleStep(0.1);
    hdrGammaSpin->setValue(1.0);
    hf->addRow(ct::i18n::tr("Dark / Sat / Gamma"), line({hdrDarkSpin, hdrSatSpin, hdrGammaSpin}));
    series->addRow(hdrBox);

    series->addRow(button(ct::i18n::tr("Preview current group result"), [this] {
        view->setCurrentIndex(1);
        updatePreview();
    }));
    connect(combine, &QComboBox::currentIndexChanged, this, [this] { updateCombinePanels(); });
    updateCombinePanels();

    // Tab 4: Tasks
    auto *jobs = page(ct::i18n::tr("Batch Tasks"));
    backend->addItems({ct::i18n::tr("Auto"), QStringLiteral("CPU"), ct::i18n::tr("Prefer CUDA")});
    jobs->addRow(ct::i18n::tr("Backend"), backend);
    jobs->addRow(ct::i18n::tr("Workers"), threads = spin(0, 0, std::max(10, QThread::idealThreadCount())));
    threads->setSpecialValueText(ct::i18n::tr("Auto"));
    memBudgetSpin = spin(75, 10, 90);
    memBudgetSpin->setSuffix(QStringLiteral("%"));
    memBudgetSpin->setSingleStep(5);
    memBudgetSpin->setToolTip(ct::i18n::tr("Maximum physical RAM budget for batch processing (10%–90%, default 75%)"));
    jobs->addRow(ct::i18n::tr("Memory limit"), memBudgetSpin);
    verifyPixelsCheck = new QCheckBox(ct::i18n::tr("Write-time pixel readback verify"));
    verifyPixelsCheck->setToolTip(
        ct::i18n::tr("Default checks file size and format headers only for maximum speed. Enable to re-decode and verify every pixel after writing."));
    jobs->addRow(verifyPixelsCheck);
    jobs->addRow(strictVerifyCheck = new QCheckBox(ct::i18n::tr("Strict GPU/CPU per-frame verify (debug)")));
    jobs->addRow(line({
        folder = button(ct::i18n::tr("Open job folder"), [this] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(last.folder));
        }),
        openResultBtn = button(ct::i18n::tr("Open first output"), [this] {
            const QString outPath = firstWrittenOutputPath();
            if (!outPath.isEmpty() && hooks_.openInMainWindow)
                hooks_.openInMainWindow(outPath);
        })
    }));
    jobs->addRow(button(ct::i18n::tr("Load interrupted plan"), [this] {
        if (!control) load(true);
    }));
    jobs->addRow(line({
        retry = button(ct::i18n::tr("Resume job"), [this] {
            auto resume = plan();
            resume.recoverFrom = previous.recoverFrom;
            run(resume);
        }),
        retryFailed = button(ct::i18n::tr("Retry failed only"), [this] {
            QStringList failedInputs;
            for (const auto &entry : last.entries) {
                const auto o = entry.toObject();
                if (o.contains(QStringLiteral("error")) && !o[QStringLiteral("skipped")].toBool()) {
                    const QString inp = o[QStringLiteral("input")].toString();
                    if (!inp.isEmpty()) failedInputs << inp;
                }
            }
            if (failedInputs.isEmpty()) return;
            auto retryPlan = plan();
            retryPlan.retryOnlyInputs = failedInputs;
            run(retryPlan);
        })
    }));
    jobs->addRow(failDetailsBtn = button(ct::i18n::tr("Inspect failure details"), [this] {
        showFailureDetailsDialog();
    }));
    retry->setEnabled(false);
    retryFailed->setEnabled(false);
    folder->setEnabled(false);
    openResultBtn->setEnabled(false);
    failDetailsBtn->setEnabled(false);

}

} // namespace ct::detail
