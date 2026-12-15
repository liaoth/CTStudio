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

namespace {
QString t(const char *en, const char *zh) { return batchText(en, zh); }
QString translated(const QString &v) { return translatedDynamic(v); }
} // namespace

void BatchStudioDialog::updateCombinePanels() {
    const auto c = Combine(combine->currentIndex());
    if (regBox) regBox->setVisible(c == Combine::Register);
    if (stitchBox) stitchBox->setVisible(c == Combine::Stitch);
    if (hdrBox) hdrBox->setVisible(c == Combine::Hdr);
}


void BatchStudioDialog::types() {
    auto id = type->currentData().toInt();
    type->clear();
    type->addItem(t("Source", "保持原类型"), -1);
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

        layout->addRow(t("Auto range (min..max)", "自动适配范围"), autoBox);
        layout->addRow(t("Window center (L)", "窗位 (L)"), wcSpin);
        layout->addRow(t("Window width (W)", "窗宽 (W)"), wwSpin);
        layout->addRow(t("Gamma", "Gamma"), gammaSpin);
        layout->addRow(t("Invert", "反相"), invBox);
        layout->addRow(t("Pseudocolor LUT", "伪彩色表"), lutCombo);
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
                box->addItem(translated(d.enumLabels[j]), d.enumValues.value(j, d.enumLabels[j]));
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
        widget->setToolTip(translated(d.tooltip));
        layout->addRow(translated(d.label), widget);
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
    auto *output = page(t("Convert", "转换"));
    deidentifyCheck = new QCheckBox(t("DICOM de-identification", "DICOM 去标识化"));
    ext->addItems(io::ImageCodecRegistry::extensions());
    ext->setCurrentText(QStringLiteral("tif"));
    connect(ext, &QComboBox::currentIndexChanged, this, [this] { types(); });
    types();
    type->setCurrentIndex(0);
    output->addRow(t("Format", "输出格式"), ext);
    output->addRow(t("Pixel type", "像素类型"), type);
    mapping->addItems({t("Shared range", "整批统一映射"), t("Per slice", "逐张自动映射"),
                       t("Custom", "自定义范围"), t("Round and clamp", "保留数值并限幅")});
    output->addRow(t("Mapping", "数值映射"), mapping);
    output->addRow(t("Low / High", "下限 / 上限"), line({low, high}));
    auto updateMappingInputs = [this] {
        low->setEnabled(mapping->currentIndex() == 2);
        high->setEnabled(low->isEnabled());
    };
    connect(mapping, &QComboBox::currentIndexChanged, this, updateMappingInputs);
    updateMappingInputs();

    output->addRow(histWidget);
    convStatsLabel->setWordWrap(true);
    output->addRow(convStatsLabel);
    output->addRow(button(t("Analyze conversion (histogram && error)", "转换预检（直方图与量化误差）"),
                          [this] { analyzeConversion(); }));

    auto *note = new QLabel(t("Reducing bit depth is not strictly reversible. A mapping report is saved.",
                              "降低位深不可完全逆转，任务目录将保存完整映射参数与报告。"));
    note->setWordWrap(true);
    output->addRow(note);
    output->addRow(t("Prefix / suffix", "前缀 / 后缀"), line({prefix, suffix}));
    output->addRow(t("JPEG quality", "JPEG 质量"), quality = spin(95, 1, 100));
    output->addRow(createJobFolderCheck = new QCheckBox(t("Create timestamped job folder", "创建独立任务目录（CTStudio_时间）")));
    createJobFolderCheck->setChecked(true);
    output->addRow(preserveDirCheck = new QCheckBox(t("Preserve source directory structure", "保留源目录结构")));
    output->addRow(addSeqNumCheck = new QCheckBox(t("Add sequence number prefix", "文件名前添加顺序编号")));
    output->addRow(deidentifyCheck);
    output->addRow(big = new QCheckBox(t("Big-endian RAW output", "RAW 输出大端字节序")));

    output->addRow(forceRawCheck = new QCheckBox(t("Custom RAW mode (e.g. .rvct / .bin)", "自定义 RAW 模式（如 .rvct / .bin）")));
    output->addRow(t("RAW input W / H", "RAW 输入宽高"),
                   line({rw = spin(settings.lastRawWidth(), 1),
                         rh = spin(settings.lastRawHeight(), 1),
                         button(t("Detect", "智能推断"), [this] { runSmartDetectRaw(); })}));
    for (int i = 0; i < 9; ++i)
        rawType->addItem(io::pixelInfo(io::RawPixelType(i)).name);
    rawType->setCurrentIndex(settings.lastRawPixelType());
    output->addRow(t("RAW input type", "RAW 输入类型"), rawType);
    output->addRow(t("Header bytes", "头偏移字节"),
                   offset = spin(settings.lastRawHeaderBytes(), 0, INT_MAX));
    output->addRow(rawBig = new QCheckBox(t("Big-endian RAW input", "RAW 输入大端字节序")));
    rawBig->setChecked(settings.lastRawBigEndian());

    // Tab 1: Crop
    auto *crop = page(t("Crop", "裁剪"));
    auto *hint = new QLabel(t("Enable 'Draw ROI' below the preview window to drag a crop box directly on the image.",
                              "点击预览下方「框选裁剪 ROI」即可在原图上直接拖动绘制/调整裁剪框，与坐标实时双向同步。"));
    hint->setWordWrap(true);
    crop->addRow(hint);
    crop->addRow(QStringLiteral("X / Y"), line({x = spin(), y = spin()}));
    crop->addRow(t("W / H", "宽 / 高"), line({w = spin(), h = spin()}));
    crop->addRow(t("Z range", "Z 起止"), line({z0 = spin(), z1 = spin(-1, -1)}));
    z1->setSpecialValueText(t("End", "末层"));
    oobMode->addItems({t("Reject out-of-bounds (default)", "阻止越界裁剪（默认）"),
                       t("Auto-clip to image bounds", "自动裁边至图像范围"),
                       t("Skip out-of-bounds files", "跳过越界文件")});
    crop->addRow(t("Out-of-bounds", "越界处理"), oobMode);
    crop->addRow(button(t("Pre-check out-of-bounds files", "预检越界文件（标红提示）"),
                        [this] { checkOutOfBoundsFiles(); }));
    crop->addRow(after = new QCheckBox(t("Crop after filters", "处理后裁剪")));
    crop->addRow(relative = new QCheckBox(t("Scale with image size", "按原图比例适配")));
    connect(relative, &QCheckBox::toggled, this, [this](bool on) {
        if (on && previewWin && previewWin->canvas())
            reference = previewWin->canvas()->imageSize();
    });
    crop->addRow(button(t("Set ROI for selected group", "为当前手动分组设置 ROI"), [this] {
        if (auto *item = files->currentItem()) {
            auto group = item->data(Qt::UserRole).toString();
            if (!group.isEmpty())
                groupRegions[group] = region();
            else
                status->setText(t("Assign a manual group first", "请先在左侧手动分组"));
        }
    }));
    crop->addRow(button(t("Reset crops", "重置全部裁剪"), [this] {
        setRegion({});
        groupRegions.clear();
    }));
    for (auto *box : {x, y, w, h}) {
        connect(box, &QSpinBox::valueChanged, this, [this] { syncRoiToPreviewWindow(); });
    }

    // Tab 2: Filters
    auto *alg = page(t("Filters", "处理"));
    filters->setSizeAdjustPolicy(QComboBox::AdjustToMinimumContentsLengthWithIcon);
    auto addFilterItem = [&](const QString &iconName, const QString &label, const QString &id) {
        const int row = filters->count();
        filters->addItem(IconManager::instance().icon(iconName, 16), label, id);
        filters->setItemData(row, iconName, Qt::UserRole + 10);
    };
    for (auto &a : ImageFilterRegistry::instance().all()) {
        if (!a->isTemporalMultiFrame()) {
            addFilterItem(a->iconName(), translated(a->displayName()), a->id());
        }
    }
    addFilterItem(QStringLiteral("arrow_reset"), t("Rotate 90°", "旋转 90°"), QStringLiteral("rotate90"));
    addFilterItem(QStringLiteral("color"),
                  t("Display Mapping (W/L, Gamma, Pseudocolor)", "显示映射导出（窗宽窗位/Gamma/伪彩色）"),
                  QStringLiteral("display.map"));
    connect(&IconManager::instance(), &IconManager::iconsChanged, this, [this] {
        for (int r = 0; r < filters->count(); ++r) {
            const QString ic = filters->itemData(r, Qt::UserRole + 10).toString();
            if (!ic.isEmpty()) filters->setItemIcon(r, IconManager::instance().icon(ic, 16));
        }
    });
    alg->addRow(filters);
    alg->addRow(line({button(t("Add step", "添加步骤"),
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
                      button(t("Import recipe", "导入配方"), [this] {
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
    alg->addRow(line({button(t("Parameters", "编辑参数"), [this] { parameters(); }),
                      button(t("Remove", "移除"), [this] {
                          delete steps->takeItem(steps->currentRow());
                          schedulePreview();
                      })}));
    alg->addRow(new QLabel(t("Drag to reorder. Uncheck to skip.", "拖动排序，取消勾选可跳过步骤。")));

    // Tab 3: Series & Multi-Image (Registration / Stitching / HDR full options!)
    auto *series = page(t("Series", "序列与多图"));
    combine->addItems({t("Separate", "独立输出"),
                       t("Merge volume", "合并体数据"),
                       t("Average", "帧平均"),
                       t("Sliding average", "滑动平均"),
                       t("Recursive", "递归滤波"),
                       t("Stitch", "批量图像拼接"),
                       t("HDR fusion", "批量 HDR 融合"),
                       t("Register (ITK)", "批量图像配准 (ITK)")});
    series->addRow(t("Mode", "处理模式"), combine);
    series->addRow(split = new QCheckBox(t("Read all slices", "读取全部切片")));
    series->addRow(t("Group size", "每组张数"), groupSize = spin());
    groupSize->setSpecialValueText(t("Automatic (by folder/series)", "自动（按目录或序列）"));
    series->addRow(t("Filename regex", "文件名分组正则"), rule);
    series->addRow(manual = new QCheckBox(t("Use identity axes and zero origin", "指定单位方向和零原点")));
    series->addRow(t("Spacing XYZ (mm)", "间距 XYZ (mm)"), spacing);
    series->addRow(t("Sliding window", "滑动窗口"), window = spin(4, 1, 256));

    // Registration sub-panel
    regBox = new QGroupBox(t("ITK Registration Options", "批量图像配准参数 (ITK)"));
    auto *rf = new QFormLayout(regBox);
    regFixedEdit->setPlaceholderText(t("Empty = align to 1st image of each group", "留空 = 以每组首帧为基准"));
    rf->addRow(t("Fixed reference", "固定基准图"),
               line({regFixedEdit,
                     button(t("Browse", "选择"), [this] {
                         auto f = QFileDialog::getOpenFileName(this, t("Select fixed reference", "选择配准基准图"));
                         if (!f.isEmpty()) regFixedEdit->setText(f);
                     }),
                     button(t("Clear", "清空"), [this] { regFixedEdit->clear(); })}));
    regTransformCombo->addItems({t("Translation 2D", "二维平移 (Translation)"),
                                 t("Rigid Euler 2D", "二维刚体平移+旋转 (Rigid)"),
                                 t("Affine 2D", "二维仿射变换 (Affine)"),
                                 t("B-Spline Deformable", "B 样条非刚性形变 (B-Spline)")});
    regTransformCombo->setCurrentIndex(1);
    rf->addRow(t("Transform", "变换模型"), regTransformCombo);
    regMetricCombo->addItems({t("Mattes Mutual Info", "互信息 (Mattes MI)"),
                              t("Mean Squares", "均方差 (Mean Squares)")});
    rf->addRow(t("Metric", "相似性测度"), regMetricCombo);
    regItersSpin = spin(120, 10, 1000);
    regLevelsSpin = spin(3, 1, 5);
    rf->addRow(t("Iterations / Levels", "迭代 / 金字塔层"), line({regItersSpin, regLevelsSpin}));
    regOutputCombo->addItems({t("Aligned image", "配准对齐灰度图"),
                              t("Absolute difference", "绝对差异图 |Fixed - Aligned|"),
                              t("Checkerboard", "棋盘格对比图"),
                              t("Red-Cyan overlay (RGB)", "红青叠加对比图 (RGB)")});
    rf->addRow(t("Output type", "输出视图"), regOutputCombo);
    series->addRow(regBox);

    // Stitching sub-panel
    stitchBox = new QGroupBox(t("Batch Stitching Options", "批量图像拼接参数"));
    auto *sf = new QFormLayout(stitchBox);
    stitch->addItems({t("16-bit Horizontal", "16位横向拼接"),
                      t("16-bit Vertical", "16位纵向拼接"),
                      t("16-bit Grid", "16位网格拼接"),
                      t("OpenCV Scans", "OpenCV 扫描拼接"),
                      t("OpenCV Panorama", "OpenCV 全景拼接")});
    sf->addRow(t("Layout mode", "拼接模式"), stitch);
    stitchBlendCombo->addItems({t("Feather blend", "羽化融合 (Feather)"),
                                t("Multi-band Laplacian", "多频带拉普拉斯融合")});
    stitchBlendCombo->setCurrentIndex(1);
    sf->addRow(t("Blend mode", "接缝融合"), stitchBlendCombo);
    cols = spin(2, 1, 200);
    stitchOverlapSpin = new QDoubleSpinBox;
    stitchOverlapSpin->setRange(5.0, 80.0);
    stitchOverlapSpin->setValue(25.0);
    stitchOverlapSpin->setSuffix(QStringLiteral(" %"));
    sf->addRow(t("Grid cols / Overlap", "网格列数 / 重叠率"), line({cols, stitchOverlapSpin}));
    stitchGainCheck = new QCheckBox(t("Exposure / gain compensation", "自动增益与曝光均衡"));
    stitchGainCheck->setChecked(true);
    sf->addRow(stitchGainCheck);
    stitchManualCheck = new QCheckBox(t("Use manual stage step (px)", "启用手动机械步距 (px)"));
    sf->addRow(stitchManualCheck);
    stitchStepXSpin = spin(0, -100000, 100000);
    stitchStepYSpin = spin(0, -100000, 100000);
    sf->addRow(t("Step X / Y (px)", "步距 X / Y"), line({stitchStepXSpin, stitchStepYSpin}));
    series->addRow(stitchBox);

    // HDR sub-panel
    hdrBox = new QGroupBox(t("Batch HDR Fusion Options", "批量 HDR 图像融合参数"));
    auto *hf = new QFormLayout(hdrBox);
    hdrModeCombo->addItems({t("Industrial 16-bit Linear", "16位工业线性加权融合"),
                            t("Mertens Exposure Fusion", "Mertens 多曝光融合")});
    hf->addRow(t("Fusion mode", "融合模式"), hdrModeCombo);
    hdrToneCombo->addItems({t("Linear", "线性映射"),
                            t("Log compress", "对数压缩 (Log)"),
                            t("Reinhard", "Reinhard 色调映射"),
                            t("Drago", "Drago 色调映射")});
    hdrToneCombo->setCurrentIndex(1);
    hf->addRow(t("Tone curve", "色调映射"), hdrToneCombo);
    weights->setPlaceholderText(t("Empty = auto 1, 2, 4… or enter comma list", "留空自动 1, 2, 4… 或手动填逗号序列"));
    hf->addRow(t("Exposures", "曝光权重序列"), weights);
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
    hf->addRow(t("Dark / Sat / Gamma", "暗底 / 饱和 / γ"), line({hdrDarkSpin, hdrSatSpin, hdrGammaSpin}));
    series->addRow(hdrBox);

    series->addRow(button(t("Preview current group result", "预览当前组配准/拼接/HDR 效果"), [this] {
        view->setCurrentIndex(1);
        updatePreview();
    }));
    connect(combine, &QComboBox::currentIndexChanged, this, [this] { updateCombinePanels(); });
    updateCombinePanels();

    // Tab 4: Tasks
    auto *jobs = page(t("Tasks", "任务"));
    backend->addItems({t("Auto", "自动"), QStringLiteral("CPU"), t("Prefer CUDA", "GPU 优先")});
    jobs->addRow(t("Backend", "计算后端"), backend);
    jobs->addRow(t("Workers", "工作线程"), threads = spin(0, 0, std::max(10, QThread::idealThreadCount())));
    threads->setSpecialValueText(t("Auto", "自动"));
    memBudgetSpin = spin(75, 10, 90);
    memBudgetSpin->setSuffix(QStringLiteral("%"));
    memBudgetSpin->setSingleStep(5);
    memBudgetSpin->setToolTip(t("Maximum physical RAM budget for batch processing (10%–90%, default 75%)",
                                "批处理可占用的物理内存上限（10%～90%，默认 75%）"));
    jobs->addRow(t("Memory limit", "内存上限"), memBudgetSpin);
    verifyPixelsCheck = new QCheckBox(t("Write-time pixel readback verify", "写后逐像素回读校验"));
    verifyPixelsCheck->setToolTip(
        t("Default checks file size and format headers only for maximum speed. Enable to re-decode and verify every pixel after writing.",
          "默认仅校验返回码、文件大小与格式头以获得最高吞吐；勾选后会在写盘后重新解码并逐像素比对。"));
    jobs->addRow(verifyPixelsCheck);
    jobs->addRow(strictVerifyCheck = new QCheckBox(t("Strict GPU/CPU per-frame verify (debug)", "严格 GPU/CPU 逐帧核验（调试）")));
    jobs->addRow(line({
        folder = button(t("Open job folder", "打开任务目录"), [this] {
            QDesktopServices::openUrl(QUrl::fromLocalFile(last.folder));
        }),
        openResultBtn = button(t("Open first output", "在主窗口打开结果"), [this] {
            const QString outPath = firstWrittenOutputPath();
            if (!outPath.isEmpty() && hooks_.openInMainWindow)
                hooks_.openInMainWindow(outPath);
        })
    }));
    jobs->addRow(button(t("Load interrupted plan", "加载中断任务 plan.json"), [this] {
        if (!control) load(true);
    }));
    jobs->addRow(line({
        retry = button(t("Resume job", "恢复任务"), [this] {
            auto resume = plan();
            resume.recoverFrom = previous.recoverFrom;
            run(resume);
        }),
        retryFailed = button(t("Retry failed only", "仅重试失败项"), [this] {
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
    jobs->addRow(failDetailsBtn = button(t("Inspect failure details", "查看失败详情"), [this] {
        showFailureDetailsDialog();
    }));
    retry->setEnabled(false);
    retryFailed->setEnabled(false);
    folder->setEnabled(false);
    openResultBtn->setEnabled(false);
    failDetailsBtn->setEnabled(false);

}

} // namespace ct::detail
