#include "ui/dialogs/AdvancedImageDialogs.h"
#include "i18n/TranslatorLoader.h"

#include "AppSettings.h"
#include "imaging/ImageProcessingRuntime.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"
#include "ui/components/UiPrimitives.h"
#include "ui/windows/ImageWindow.h"

#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QFileInfo>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QProgressBar>
#include <QPushButton>
#include <QSet>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTabWidget>
#include <QTableWidget>
#include <QVBoxLayout>

#include <algorithm>
#include <optional>

namespace ct {
namespace {

QString summarizeParamMap(const proc::FilterParameterMap &map) {
    QStringList parts;
    for (auto it = map.cbegin(); it != map.cend(); ++it) {
        parts << QStringLiteral("%1=%2").arg(it.key(), it.value().toString());
    }
    return parts.join(QStringLiteral(", "));
}

bool editStepParametersModal(const proc::IImageFilterAlgorithm &algo,
                             proc::FilterParameterMap *params,
                             QWidget *parent) {
    if (!params) return false;
    QDialog dlg(parent);
    dlg.setWindowTitle(ct::i18n::tr("Edit Step Parameters · %1").arg(ct::i18n::trDynamic(algo.displayName())));
    dlg.setMinimumWidth(340);
    auto *lay = new QVBoxLayout(&dlg);
    ui::bindStandardLayout(lay);
    auto *form = new QFormLayout;
    ui::bindStandardLayout(form, false);

    QHash<QString, QWidget *> editors;
    for (const auto &desc : algo.parameterSchema()) {
        const QVariant val = params->contains(desc.key) ? params->value(desc.key) : desc.defaultValue;
        QWidget *ed = nullptr;
        switch (desc.kind) {
        case proc::ParameterKind::Int: {
            auto *s = new QSpinBox(&dlg);
            s->setRange(static_cast<int>(desc.minValue), static_cast<int>(desc.maxValue));
            s->setSingleStep(std::max(1, static_cast<int>(desc.step)));
            if (!desc.unit.isEmpty()) s->setSuffix(QStringLiteral(" ") + ct::i18n::trDynamic(desc.unit));
            s->setValue(val.toInt());
            ed = s;
            break;
        }
        case proc::ParameterKind::Double: {
            auto *ds = new QDoubleSpinBox(&dlg);
            ds->setDecimals(desc.decimals);
            ds->setRange(desc.minValue, desc.maxValue);
            ds->setSingleStep(desc.step);
            if (!desc.unit.isEmpty()) ds->setSuffix(QStringLiteral(" ") + ct::i18n::trDynamic(desc.unit));
            ds->setValue(val.toDouble());
            ed = ds;
            break;
        }
        case proc::ParameterKind::Bool: {
            auto *chk = new QCheckBox(ct::i18n::tr("Enable"), &dlg);
            chk->setChecked(val.toBool());
            ed = chk;
            break;
        }
        case proc::ParameterKind::Enum: {
            auto *cb = new QComboBox(&dlg);
            for (int i = 0; i < desc.enumLabels.size(); ++i) {
                cb->addItem(ct::i18n::trDynamic(desc.enumLabels[i]),
                            i < desc.enumValues.size() ? desc.enumValues[i] : desc.enumLabels[i]);
            }
            const int idx = cb->findData(val.toString());
            if (idx >= 0) cb->setCurrentIndex(idx);
            ed = cb;
            break;
        }
        case proc::ParameterKind::FilePath: {
            auto *le = new QLineEdit(val.toString(), &dlg);
            ed = le;
            break;
        }
        }
        if (ed) {
            ed->setToolTip(ct::i18n::trDynamic(desc.tooltip));
            editors.insert(desc.key, ed);
            form->addRow(ct::i18n::trDynamic(desc.label) + QStringLiteral(":"), ed);
        }
    }
    lay->addLayout(form);
    auto *bb = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
    lay->addWidget(bb);
    QObject::connect(bb, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
    QObject::connect(bb, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
    if (dlg.exec() != QDialog::Accepted) return false;

    for (const auto &desc : algo.parameterSchema()) {
        QWidget *w = editors.value(desc.key, nullptr);
        if (!w) continue;
        switch (desc.kind) {
        case proc::ParameterKind::Int:
            params->insert(desc.key, qobject_cast<QSpinBox *>(w)->value());
            break;
        case proc::ParameterKind::Double:
            params->insert(desc.key, qobject_cast<QDoubleSpinBox *>(w)->value());
            break;
        case proc::ParameterKind::Bool:
            params->insert(desc.key, qobject_cast<QCheckBox *>(w)->isChecked());
            break;
        case proc::ParameterKind::Enum:
            params->insert(desc.key, qobject_cast<QComboBox *>(w)->currentData().toString());
            break;
        case proc::ParameterKind::FilePath:
            params->insert(desc.key, qobject_cast<QLineEdit *>(w)->text().trimmed());
            break;
        }
    }
    return true;
}

} // namespace

// ============================================================================
// PresetRecipeDialog (Multi-Step Linear Processing Recipes + Batch Execution)
// ============================================================================

PresetRecipeDialog::PresetRecipeDialog(ActiveWindowGetter activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("PresetRecipeDialog"));
    setWindowTitle(ct::i18n::tr("Preset Recipes"));
    setMinimumSize(420, 340);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("Multi-Step Processing Recipes (Versioned JSON Presets)"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    targetWindowLabel_ = new QLabel(ct::i18n::tr("No active image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);

    auto *splitRow = new QHBoxLayout;
    splitRow->setSpacing(12);

    // Left panel: saved recipes list
    auto *leftCard = new QFrame(this);
    leftCard->setObjectName(QStringLiteral("SettingsCard"));
    leftCard->setMinimumWidth(264);
    leftCard->setMaximumWidth(290);
    auto *leftLay = new QVBoxLayout(leftCard);
    ui::bindStandardLayout(leftLay, false);
    recipeList_ = new QListWidget(leftCard);
    leftLay->addWidget(new QLabel(ct::i18n::tr("Saved Recipes:"), leftCard));
    leftLay->addWidget(recipeList_, 1);

    auto *listBtns1 = new QHBoxLayout;
    auto *newBtn = new QPushButton(ct::i18n::tr("New"), leftCard);
    newBtn->setProperty("variant", QStringLiteral("secondary"));
    deleteRecipeBtn_ = new QPushButton(ct::i18n::tr("Delete"), leftCard);
    deleteRecipeBtn_->setProperty("variant", QStringLiteral("secondary"));
    listBtns1->addWidget(newBtn);
    listBtns1->addWidget(deleteRecipeBtn_);
    leftLay->addLayout(listBtns1);

    auto *listBtns2 = new QHBoxLayout;
    auto *importBtn = new QPushButton(ct::i18n::tr("Import JSON..."), leftCard);
    importBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *exportBtn = new QPushButton(ct::i18n::tr("Export JSON..."), leftCard);
    exportBtn->setProperty("variant", QStringLiteral("secondary"));
    listBtns2->addWidget(importBtn);
    listBtns2->addWidget(exportBtn);
    leftLay->addLayout(listBtns2);
    splitRow->addWidget(leftCard);

    // Right panel: recipe steps editor
    auto *rightCard = new QFrame(this);
    rightCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *rightLay = new QVBoxLayout(rightCard);
    ui::bindStandardLayout(rightLay, false);

    auto *metaForm = new QFormLayout;
    metaForm->setSpacing(6);
    nameEdit_ = new QLineEdit(rightCard);
    descEdit_ = new QLineEdit(rightCard);
    metaForm->addRow(ct::i18n::tr("Recipe Name:"), nameEdit_);
    metaForm->addRow(ct::i18n::tr("Description:"), descEdit_);
    rightLay->addLayout(metaForm);

    stepsTable_ = ui::createStandardTable(
        {ct::i18n::tr("Enable"), ct::i18n::tr("Step Algorithm"), ct::i18n::tr("Parameter Summary")}, rightCard);
    stepsTable_->setColumnWidth(0, 48);
    stepsTable_->setColumnWidth(1, 130);
    stepsTable_->horizontalHeader()->setStretchLastSection(true);
    rightLay->addWidget(stepsTable_, 1);

    auto *stepAddRow = new QHBoxLayout;
    addAlgoCombo_ = new QComboBox(rightCard);
    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || algo->isTemporalMultiFrame()) continue;
        addAlgoCombo_->addItem(ct::i18n::trDynamic(algo->displayName()), algo->id());
    }
    auto *addStepBtn = new QPushButton(ct::i18n::tr("Add Step"), rightCard);
    addStepBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *editStepBtn = new QPushButton(ct::i18n::tr("Edit Parameters"), rightCard);
    editStepBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *upBtn = new QPushButton(ct::i18n::tr("Move Up"), rightCard);
    upBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *downBtn = new QPushButton(ct::i18n::tr("Move Down"), rightCard);
    downBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *rmStepBtn = new QPushButton(ct::i18n::tr("Remove"), rightCard);
    rmStepBtn->setProperty("variant", QStringLiteral("secondary"));
    stepAddRow->addWidget(addAlgoCombo_, 1);
    stepAddRow->addWidget(addStepBtn);
    stepAddRow->addWidget(editStepBtn);
    stepAddRow->addWidget(upBtn);
    stepAddRow->addWidget(downBtn);
    stepAddRow->addWidget(rmStepBtn);
    rightLay->addLayout(stepAddRow);

    // Optional end-of-recipe display mapping
    auto *dispRow = new QHBoxLayout;
    applyDisplayCheck_ = new QCheckBox(ct::i18n::tr("Apply Display Preset After:"), rightCard);
    autoWlCheck_ = new QCheckBox(ct::i18n::tr("Percentile Auto W/L"), rightCard);
    autoWlCheck_->setChecked(true);
    gammaSpin_ = new QDoubleSpinBox(rightCard);
    gammaSpin_->setRange(0.10, 5.00);
    gammaSpin_->setSingleStep(0.1);
    gammaSpin_->setValue(1.00);
    gammaSpin_->setPrefix(QStringLiteral("γ "));
    invertCheck_ = new QCheckBox(ct::i18n::tr("Invert"), rightCard);
    dispRow->addWidget(applyDisplayCheck_);
    dispRow->addWidget(autoWlCheck_);
    dispRow->addWidget(gammaSpin_);
    dispRow->addWidget(invertCheck_);
    dispRow->addStretch(1);
    rightLay->addLayout(dispRow);

    splitRow->addWidget(rightCard, 1);
    root->addLayout(splitRow, 1);

    statusLabel_ = new QLabel(ct::i18n::tr("Ready"), this);
    statusLabel_->setObjectName(QStringLiteral("PanelNote"));
    root->addWidget(statusLabel_);

    auto *actRow = new QHBoxLayout;
    applyOnRawCheck_ = new QCheckBox(ct::i18n::tr("Apply on original image"), this);
    applyOnRawCheck_->setChecked(true);
    auto *saveBtn = new QPushButton(ct::i18n::tr("Save Recipe"), this);
    saveBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *batchBtn = new QPushButton(ct::i18n::tr("Batch Process Disk Files..."), this);
    batchBtn->setProperty("variant", QStringLiteral("secondary"));
    runBtn_ = new QPushButton(ct::i18n::tr("Apply Recipe to Active Image"), this);
    runBtn_->setProperty("variant", QStringLiteral("primary"));
    actRow->addWidget(applyOnRawCheck_);
    actRow->addStretch(1);
    actRow->addWidget(saveBtn);
    actRow->addWidget(batchBtn);
    actRow->addWidget(runBtn_);
    root->addLayout(actRow);

    // Connections
    connect(recipeList_, &QListWidget::currentRowChanged, this, [this](int row) {
        if (row < 0 || !recipeList_->item(row)) return;
        const QString id = recipeList_->item(row)->data(Qt::UserRole).toString();
        proc::ProcessingRecipePreset r;
        if (proc::ProcessingPresetStore::instance().findRecipe(id, &r)) {
            loadRecipeIntoEditor(r);
        }
    });
    connect(newBtn, &QPushButton::clicked, this, [this]() {
        proc::ProcessingRecipePreset blank;
        blank.name = ct::i18n::tr("Custom Processing Recipe");
        blank.description = ct::i18n::tr("Execute multi-step image processing sequentially");
        loadRecipeIntoEditor(blank);
        recipeList_->clearSelection();
    });
    connect(saveBtn, &QPushButton::clicked, this, [this]() {
        auto r = collectRecipeFromEditor();
        if (r.builtIn) {
            r.id.clear();
            r.builtIn = false;
        }
        // Prevent accidental overwrite or ambiguous duplicate recipe names (P1-23).
        for (const auto &existing : proc::ProcessingPresetStore::instance().allRecipes()) {
            if (!existing.builtIn && existing.id != r.id &&
                existing.name.compare(r.name, Qt::CaseInsensitive) == 0) {
                const auto ans = QMessageBox::question(
                    this, ct::i18n::tr("Recipe Name Already Exists"),
                    ct::i18n::tr("A user recipe named \"%1\" already exists. Overwrite it?\nChoose No to keep the existing recipe and cancel saving.")
                        .arg(r.name),
                    QMessageBox::Yes | QMessageBox::No, QMessageBox::No);
                if (ans != QMessageBox::Yes) {
                    statusLabel_->setText(ct::i18n::tr("Save canceled; rename the recipe and try again"));
                    return;
                }
                r.id = existing.id;
                break;
            }
        }
        QString err;
        if (proc::ProcessingPresetStore::instance().saveRecipe(r, &err)) {
            reloadRecipeList(r.id);
            statusLabel_->setText(ct::i18n::tr("Saved recipe \"%1\"").arg(r.name));
            if (onStatusFeedback) onStatusFeedback(statusLabel_->text(), false);
        } else {
            statusLabel_->setText(err);
        }
    });
    connect(deleteRecipeBtn_, &QPushButton::clicked, this, [this]() {
        if (editingRecipe_.id.isEmpty() || editingRecipe_.builtIn) return;
        QString err;
        if (proc::ProcessingPresetStore::instance().deleteRecipe(editingRecipe_.id, &err)) {
            reloadRecipeList();
            statusLabel_->setText(ct::i18n::tr("Deleted user recipe"));
        } else {
            statusLabel_->setText(err);
        }
    });
    connect(importBtn, &QPushButton::clicked, this, [this]() {
        const QString path = QFileDialog::getOpenFileName(
            this, ct::i18n::tr("Import Processing Recipe JSON"),
            AppSettings::instance().lastImageDirectory(), QStringLiteral("JSON (*.json)"));
        if (path.isEmpty()) return;
        proc::ProcessingRecipePreset imported;
        QString err;
        if (proc::ProcessingPresetStore::instance().importRecipeFromFile(path, &imported, &err)) {
            reloadRecipeList(imported.id);
            statusLabel_->setText(ct::i18n::tr("Imported recipe \"%1\"").arg(imported.name));
        } else {
            statusLabel_->setText(err);
            if (onStatusFeedback) onStatusFeedback(err, true);
        }
    });
    connect(exportBtn, &QPushButton::clicked, this, [this]() {
        const auto r = collectRecipeFromEditor();
        const QString path = QFileDialog::getSaveFileName(
            this, ct::i18n::tr("Export Processing Recipe JSON"),
            r.name + QStringLiteral(".json"), QStringLiteral("JSON (*.json)"));
        if (path.isEmpty()) return;
        QString err;
        if (proc::ProcessingPresetStore::instance().exportRecipeToFile(r, path, &err)) {
            statusLabel_->setText(ct::i18n::tr("Exported recipe to %1").arg(path));
        } else {
            statusLabel_->setText(err);
        }
    });

    connect(addStepBtn, &QPushButton::clicked, this, [this]() {
        const QString aid = addAlgoCombo_->currentData().toString();
        auto algo = proc::ImageFilterRegistry::instance().find(aid);
        if (!algo) return;
        proc::ProcessingRecipeStep st;
        st.algorithmId = algo->id();
        st.displayName = algo->displayName();
        st.params = algo->defaultParameters();
        st.enabled = true;
        editingRecipe_.steps.push_back(std::move(st));
        refreshStepsTable();
        stepsTable_->selectRow(static_cast<int>(editingRecipe_.steps.size()) - 1);
    });
    connect(editStepBtn, &QPushButton::clicked, this, &PresetRecipeDialog::editSelectedStepParams);
    connect(stepsTable_, &QTableWidget::cellDoubleClicked, this, [this](int, int) {
        editSelectedStepParams();
    });
    connect(upBtn, &QPushButton::clicked, this, [this]() {
        const int r = stepsTable_->currentRow();
        if (r > 0 && r < static_cast<int>(editingRecipe_.steps.size())) {
            std::swap(editingRecipe_.steps[static_cast<std::size_t>(r)],
                      editingRecipe_.steps[static_cast<std::size_t>(r - 1)]);
            refreshStepsTable();
            stepsTable_->selectRow(r - 1);
        }
    });
    connect(downBtn, &QPushButton::clicked, this, [this]() {
        const int r = stepsTable_->currentRow();
        if (r >= 0 && r + 1 < static_cast<int>(editingRecipe_.steps.size())) {
            std::swap(editingRecipe_.steps[static_cast<std::size_t>(r)],
                      editingRecipe_.steps[static_cast<std::size_t>(r + 1)]);
            refreshStepsTable();
            stepsTable_->selectRow(r + 1);
        }
    });
    connect(rmStepBtn, &QPushButton::clicked, this, [this]() {
        const int r = stepsTable_->currentRow();
        if (r >= 0 && r < static_cast<int>(editingRecipe_.steps.size())) {
            editingRecipe_.steps.erase(editingRecipe_.steps.begin() + r);
            refreshStepsTable();
        }
    });
    connect(runBtn_, &QPushButton::clicked, this, &PresetRecipeDialog::applyCurrentRecipeToActiveWindow);
    connect(batchBtn, &QPushButton::clicked, this, &PresetRecipeDialog::batchApplyCurrentRecipe);

    reloadRecipeList();
}

PresetRecipeDialog::~PresetRecipeDialog() {
    if (batchJobId_ != 0) {
        imaging::ImageProcessingRuntime::instance().cancelCoalescedKey(QStringLiteral("recipe.batch"));
        batchJobId_ = 0;
    }
    if (batchTaskId_ != 0 && onTaskFinish) {
        onTaskFinish(batchTaskId_);
        batchTaskId_ = 0;
    }
}

void PresetRecipeDialog::syncActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    targetWindowLabel_->setText(win ? win->displayTitle() : ct::i18n::tr("No active image"));
    runBtn_->setEnabled(win && win->hasImage() && !win->isFilterRunning());
}

void PresetRecipeDialog::reloadRecipeList(const QString &selectId) {
    const QSignalBlocker b(recipeList_);
    recipeList_->clear();
    const auto all = proc::ProcessingPresetStore::instance().allRecipes();
    int selRow = 0;
    for (int i = 0; i < static_cast<int>(all.size()); ++i) {
        const auto &r = all[static_cast<std::size_t>(i)];
        const QString lbl = r.builtIn ? (r.name + ct::i18n::tr(" [Built-in]")) : r.name;
        auto *item = new QListWidgetItem(lbl, recipeList_);
        item->setData(Qt::UserRole, r.id);
        if (!selectId.isEmpty() && r.id == selectId) selRow = i;
    }
    if (!all.empty()) {
        recipeList_->setCurrentRow(selRow);
        loadRecipeIntoEditor(all[static_cast<std::size_t>(selRow)]);
    }
}

void PresetRecipeDialog::loadRecipeIntoEditor(const proc::ProcessingRecipePreset &recipe) {
    editingRecipe_ = recipe;
    nameEdit_->setText(recipe.name);
    nameEdit_->setCursorPosition(0);
    descEdit_->setText(recipe.description);
    descEdit_->setCursorPosition(0);
    applyDisplayCheck_->setChecked(recipe.display.applyDisplay);
    autoWlCheck_->setChecked(recipe.display.autoWindowLevel);
    gammaSpin_->setValue(recipe.display.gamma);
    invertCheck_->setChecked(recipe.display.invert);
    deleteRecipeBtn_->setEnabled(!recipe.builtIn && !recipe.id.isEmpty());
    refreshStepsTable();
}

proc::ProcessingRecipePreset PresetRecipeDialog::collectRecipeFromEditor() const {
    proc::ProcessingRecipePreset r = editingRecipe_;
    r.name = nameEdit_->text().trimmed();
    if (r.name.isEmpty()) r.name = ct::i18n::tr("Untitled Recipe");
    r.description = descEdit_->text().trimmed();
    for (int i = 0; i < stepsTable_->rowCount() && i < static_cast<int>(r.steps.size()); ++i) {
        if (auto *it = stepsTable_->item(i, 0)) {
            r.steps[static_cast<std::size_t>(i)].enabled = (it->checkState() == Qt::Checked);
        }
    }
    r.display.applyDisplay = applyDisplayCheck_->isChecked();
    r.display.autoWindowLevel = autoWlCheck_->isChecked();
    r.display.gamma = gammaSpin_->value();
    r.display.invert = invertCheck_->isChecked();
    return r;
}

void PresetRecipeDialog::refreshStepsTable() {
    const QSignalBlocker b(stepsTable_);
    stepsTable_->setRowCount(static_cast<int>(editingRecipe_.steps.size()));
    for (int i = 0; i < static_cast<int>(editingRecipe_.steps.size()); ++i) {
        const auto &st = editingRecipe_.steps[static_cast<std::size_t>(i)];
        auto *chkItem = new QTableWidgetItem;
        chkItem->setFlags(Qt::ItemIsEnabled | Qt::ItemIsSelectable | Qt::ItemIsUserCheckable);
        chkItem->setCheckState(st.enabled ? Qt::Checked : Qt::Unchecked);
        stepsTable_->setItem(i, 0, chkItem);
        stepsTable_->setItem(i, 1, ui::makeReadOnlyItem(ct::i18n::trDynamic(st.displayName)));
        stepsTable_->setItem(i, 2, ui::makeReadOnlyItem(summarizeParamMap(st.params)));
    }
}

void PresetRecipeDialog::editSelectedStepParams() {
    const int r = stepsTable_->currentRow();
    if (r < 0 || r >= static_cast<int>(editingRecipe_.steps.size())) return;
    auto &st = editingRecipe_.steps[static_cast<std::size_t>(r)];
    auto algo = proc::ImageFilterRegistry::instance().find(st.algorithmId);
    if (!algo) return;
    if (editStepParametersModal(*algo, &st.params, this)) {
        refreshStepsTable();
        stepsTable_->selectRow(r);
    }
}

void PresetRecipeDialog::applyCurrentRecipeToActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->hasImage()) {
        statusLabel_->setText(ct::i18n::tr("Open or select an image window first"));
        return;
    }
    const auto recipe = collectRecipeFromEditor();
    statusLabel_->setText(ct::i18n::tr("Executing recipe \"%1\"...").arg(recipe.name));
    QPointer<PresetRecipeDialog> guard(this);
    (void)win->applyRecipeAsync(
        recipe, applyOnRawCheck_->isChecked(),
        {},
        [guard](const proc::RecipeExecutionResult &res) {
            if (!guard) return;
            guard->statusLabel_->setText(res.ok ? res.summary : res.errorMessage);
            if (guard->onStatusFeedback) {
                guard->onStatusFeedback(res.ok ? res.summary : res.errorMessage, !res.ok && !res.canceled);
            }
            guard->syncActiveWindow();
        });
}

void PresetRecipeDialog::batchApplyCurrentRecipe() {
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, ct::i18n::tr("Select Image Files for Batch Recipe Execution"),
        AppSettings::instance().lastImageDirectory(), io::openImageDialogFilter());
    if (paths.isEmpty()) return;
    const QString outDir = QFileDialog::getExistingDirectory(
        this, ct::i18n::tr("Select Batch Output Directory"),
        AppSettings::instance().lastImageDirectory());
    if (outDir.isEmpty()) return;

    const auto recipe = collectRecipeFromEditor();
    statusLabel_->setText(ct::i18n::tr("Running batch recipe (%1 images)...").arg(paths.size()));

    if (batchTaskId_ != 0 && onTaskFinish) {
        onTaskFinish(batchTaskId_);
        batchTaskId_ = 0;
    }
    QPointer<PresetRecipeDialog> guard(this);
    const quint64 taskId = onTaskBegin
                               ? onTaskBegin(ct::i18n::tr("Batch Recipe (%1 images)").arg(paths.size()), 0,
                                             [guard]() {
                                                 if (guard && guard->batchJobId_ != 0) {
                                                     imaging::ImageProcessingRuntime::instance().cancelCoalescedKey(
                                                         QStringLiteral("recipe.batch"));
                                                 }
                                             })
                               : 0;
    batchTaskId_ = taskId;
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::BackgroundBatch;
    sub.coalesceKey = QStringLiteral("recipe.batch");
    sub.receiver = this;
    sub.onProgress = [guard, taskId](int pct) {
        if (guard && taskId != 0 && guard->onTaskUpdate) guard->onTaskUpdate(taskId, pct, QString());
    };
    sub.work = [paths, outDir, recipe](const imaging::JobExecutionContext &ctx,
                                       imaging::JobOutcome &out) {
        int okCount = 0;
        QSet<QString> usedLowerOutputs;
        for (int i = 0; i < paths.size(); ++i) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                out.errorMessage = ct::i18n::tr("Batch recipe canceled");
                return;
            }
            io::LoadedCtImage loaded;
            if (!io::loadCtImageFile(paths[i], &loaded) || loaded.image.isNull()) {
                ctx.reportProgress(((i + 1) * 100) / paths.size());
                continue;
            }
            const auto fctx = ctx.toFilterContext(/*skipQImageCopy=*/false);
            const auto res = proc::ProcessingPresetStore::executeRecipe(
                proc::qImageToCvMatCopy(loaded.image), recipe, fctx);
            if (res.canceled || ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                out.errorMessage = ct::i18n::tr("Batch recipe canceled");
                return;
            }
            if (res.ok && !res.outputImage.isNull()) {
                const QString base = QFileInfo(paths[i]).completeBaseName();
                QString candidateName = base + QStringLiteral("_processed.tif");
                QString outPath = QDir(outDir).filePath(candidateName);
                int suffix = 1;
                while (usedLowerOutputs.contains(candidateName.toLower()) ||
                       QFileInfo::exists(outPath)) {
                    candidateName = QStringLiteral("%1_processed_%2.tif").arg(base).arg(suffix++);
                    outPath = QDir(outDir).filePath(candidateName);
                }
                usedLowerOutputs.insert(candidateName.toLower());
                io::SaveLosslessTiffOptions sopts;
                sopts.validBits = (res.outputImage.format() == QImage::Format_Grayscale16) ? 16 : 8;
                sopts.pixelSpacingMm = loaded.pixelSpacingMm;
                if (io::saveLosslessTiffFile(outPath, res.outputImage, sopts)) ++okCount;
            }
            ctx.reportProgress(((i + 1) * 100) / paths.size());
        }
        out.ok = true;
        out.payload = std::make_shared<int>(okCount);
    };
    sub.onCompleted = [guard, taskId, finishCb = onTaskFinish, total = paths.size(), outDir](const imaging::JobOutcome &out) {
        if (taskId != 0 && finishCb) finishCb(taskId);
        if (!guard) return;
        if (guard->batchTaskId_ == taskId) guard->batchTaskId_ = 0;
        if (guard->batchJobId_ != out.jobId) return;
        guard->batchJobId_ = 0;
        if (out.canceled) {
            guard->statusLabel_->setText(ct::i18n::tr("Batch recipe execution canceled"));
            if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), false);
            return;
        }
        const int okCount = out.payload ? *std::static_pointer_cast<int>(out.payload) : 0;
        guard->statusLabel_->setText(
            ct::i18n::tr("Batch recipe complete: %1 / %2 succeeded, written to %3")
                .arg(okCount).arg(total).arg(outDir));
        if (guard->onStatusFeedback) guard->onStatusFeedback(guard->statusLabel_->text(), okCount == 0);
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    batchJobId_ = handle.jobId;
    if (!handle.valid() && taskId != 0 && onTaskFinish) {
        if (batchTaskId_ == taskId) batchTaskId_ = 0;
        onTaskFinish(taskId);
    }
}

// ============================================================================
// MultiImageStudioDialog (ITK Registration + OpenCV/16-bit Stitching + HDR)
// ============================================================================

MultiImageStudioDialog::MultiImageStudioDialog(ActiveWindowGetter activeWindowGetter,
                                               OpenWindowsGetter openWindowsGetter,
                                               CreateResultWindowCallback createWindowCb,
                                               QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)),
      openWindowsGetter_(std::move(openWindowsGetter)),
      createWindowCb_(std::move(createWindowCb)) {
    setObjectName(QStringLiteral("MultiImageStudioDialog"));
    setWindowTitle(ct::i18n::tr("Multi-Image Registration & Fusion"));
    setMinimumSize(360, 340);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    auto *headRow = new QHBoxLayout;
    auto *title = new QLabel(ct::i18n::tr("Multi-Image Registration, Stitching & HDR Fusion"), this);
    title->setObjectName(QStringLiteral("PanelTitle"));
    auto *backendBadge = new QLabel(
        proc::isItkBackendAvailable() ? QStringLiteral("ITK 5.4 + OpenCV 4.12")
                                      : ct::i18n::tr("OpenCV 4.12 (ITK Disabled)"),
        this);
    backendBadge->setObjectName(QStringLiteral("PanelBadge"));
    headRow->addWidget(title, 1);
    headRow->addWidget(backendBadge);
    root->addLayout(headRow);

    tabs_ = new QTabWidget(this);

    // ------------------------------------------------------------------------
    // Tab 0: ITK 2D Registration
    // ------------------------------------------------------------------------
    auto *regTab = new QWidget(tabs_);
    auto *regLay = new QVBoxLayout(regTab);
    ui::bindStandardLayout(regLay);

    auto *regCard = new QFrame(regTab);
    regCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *rf = new QFormLayout(regCard);
    ui::bindStandardLayout(rf, false);

    auto *fixRow = new QHBoxLayout;
    regFixedCombo_ = new QComboBox(regCard);
    regFixedFileEdit_ = new QLineEdit(regCard);
    regFixedFileEdit_->setPlaceholderText(ct::i18n::tr("Or browse disk for fixed image..."));
    auto *fixBrowse = new QPushButton(ct::i18n::tr("Browse..."), regCard);
    fixBrowse->setProperty("variant", QStringLiteral("secondary"));
    fixRow->addWidget(regFixedCombo_, 1);
    fixRow->addWidget(regFixedFileEdit_, 1);
    fixRow->addWidget(fixBrowse);
    rf->addRow(ct::i18n::tr("Fixed Image:"), fixRow);

    auto *movRow = new QHBoxLayout;
    regMovingCombo_ = new QComboBox(regCard);
    regMovingFileEdit_ = new QLineEdit(regCard);
    regMovingFileEdit_->setPlaceholderText(ct::i18n::tr("Or browse disk for moving image..."));
    auto *movBrowse = new QPushButton(ct::i18n::tr("Browse..."), regCard);
    movBrowse->setProperty("variant", QStringLiteral("secondary"));
    movRow->addWidget(regMovingCombo_, 1);
    movRow->addWidget(regMovingFileEdit_, 1);
    movRow->addWidget(movBrowse);
    rf->addRow(ct::i18n::tr("Moving Image:"), movRow);

    regTransformCombo_ = new QComboBox(regCard);
    regTransformCombo_->setObjectName(QStringLiteral("MultiImageRegTransformCombo"));
    regTransformCombo_->addItem(ct::i18n::tr("Translation (ITK Translation)"), static_cast<int>(proc::RegistrationTransformKind::Translation));
    regTransformCombo_->addItem(ct::i18n::tr("Rigid (ITK Euler2D Translation+Rotation)"), static_cast<int>(proc::RegistrationTransformKind::RigidEuler2D));
    regTransformCombo_->addItem(ct::i18n::tr("Affine (ITK Affine Scale/Shear/Rotate)"), static_cast<int>(proc::RegistrationTransformKind::Affine));
    regTransformCombo_->addItem(ct::i18n::tr("Deformable (ITK B-Spline Non-Rigid)"), static_cast<int>(proc::RegistrationTransformKind::BSplineDeformable));
    {
        const int alignSetting = std::clamp(AppSettings::instance().multiImageAlignMode(), 0, 2);
        const proc::RegistrationTransformKind defaultKind =
            (alignSetting == 0) ? proc::RegistrationTransformKind::Translation
            : (alignSetting == 2) ? proc::RegistrationTransformKind::Affine
                                  : proc::RegistrationTransformKind::RigidEuler2D;
        const int defIdx = regTransformCombo_->findData(static_cast<int>(defaultKind));
        regTransformCombo_->setCurrentIndex(defIdx >= 0 ? defIdx : 1);
    }
    rf->addRow(ct::i18n::tr("Transform Model:"), regTransformCombo_);

    regMetricCombo_ = new QComboBox(regCard);
    regMetricCombo_->addItem(ct::i18n::tr("Mattes Mutual Information (Recommended for cross-kV/intensity)"), static_cast<int>(proc::RegistrationMetricKind::MattesMutualInformation));
    regMetricCombo_->addItem(ct::i18n::tr("Mean Squares (High accuracy, same modality)"), static_cast<int>(proc::RegistrationMetricKind::MeanSquares));
    rf->addRow(ct::i18n::tr("Similarity Metric:"), regMetricCombo_);

    auto *iterRow = new QHBoxLayout;
    regLevelsSpin_ = new QSpinBox(regCard);
    regLevelsSpin_->setRange(1, 4);
    regLevelsSpin_->setValue(3);
    regLevelsSpin_->setSuffix(ct::i18n::tr(" pyramid levels"));
    regItersSpin_ = new QSpinBox(regCard);
    regItersSpin_->setRange(20, 400);
    regItersSpin_->setValue(120);
    regItersSpin_->setSuffix(ct::i18n::tr(" iterations"));
    iterRow->addWidget(regLevelsSpin_);
    iterRow->addWidget(regItersSpin_);
    iterRow->addStretch(1);
    rf->addRow(ct::i18n::tr("Multi-Scale Optimizer:"), iterRow);

    regCompareCombo_ = new QComboBox(regCard);
    regCompareCombo_->addItem(ct::i18n::tr("Red-Cyan Overlay (Red=Fixed, Cyan=Aligned)"), static_cast<int>(proc::RegistrationComparisonKind::RedCyanOverlay));
    regCompareCombo_->addItem(ct::i18n::tr("Checkerboard Comparison"), static_cast<int>(proc::RegistrationComparisonKind::Checkerboard));
    regCompareCombo_->addItem(ct::i18n::tr("Absolute Difference |Fixed - Aligned|"), static_cast<int>(proc::RegistrationComparisonKind::AbsoluteDifference));
    regCompareCombo_->addItem(ct::i18n::tr("Aligned Grayscale Image"), static_cast<int>(proc::RegistrationComparisonKind::AlignedMoving));
    rf->addRow(ct::i18n::tr("Comparison Mode:"), regCompareCombo_);
    regLay->addWidget(regCard);

    regPreviewLabel_ = new QLabel(ct::i18n::tr("Run ITK registration to inspect overlay, checkerboard, or difference preview here"), regTab);
    regPreviewLabel_->setAlignment(Qt::AlignCenter);
    regPreviewLabel_->setMinimumHeight(170);
    regPreviewLabel_->setObjectName(QStringLiteral("SettingsCard"));
    regLay->addWidget(regPreviewLabel_, 1);

    auto *regBtns = new QHBoxLayout;
    regRunBtn_ = new QPushButton(ct::i18n::tr("Run ITK Registration"), regTab);
    regRunBtn_->setProperty("variant", QStringLiteral("primary"));
    regOpenNewBtn_ = new QPushButton(ct::i18n::tr("Open View in New Window"), regTab);
    regOpenNewBtn_->setProperty("variant", QStringLiteral("secondary"));
    regOpenNewBtn_->setEnabled(false);
    regApplyActiveBtn_ = new QPushButton(ct::i18n::tr("Write Aligned to Active Window"), regTab);
    regApplyActiveBtn_->setProperty("variant", QStringLiteral("secondary"));
    regApplyActiveBtn_->setEnabled(false);
    regBtns->addWidget(regRunBtn_, 1);
    regBtns->addWidget(regOpenNewBtn_);
    regBtns->addWidget(regApplyActiveBtn_);
    regLay->addLayout(regBtns);
    tabs_->addTab(regTab, ct::i18n::tr("Image Registration (ITK)"));

    // ------------------------------------------------------------------------
    // Tab 1: Image Stitching
    // ------------------------------------------------------------------------
    auto *stTab = new QWidget(tabs_);
    auto *stLay = new QVBoxLayout(stTab);
    ui::bindStandardLayout(stLay);

    stitchList_ = new QListWidget(stTab);
    stitchList_->setMaximumHeight(130);
    stLay->addWidget(new QLabel(ct::i18n::tr("Images to stitch (ordered left-to-right / top-to-bottom):"), stTab));
    stLay->addWidget(stitchList_);

    auto *stListBtns = new QHBoxLayout;
    auto *stAddWinBtn = new QPushButton(ct::i18n::tr("Add Open Windows"), stTab);
    stAddWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *stAddFileBtn = new QPushButton(ct::i18n::tr("Add Disk Files..."), stTab);
    stAddFileBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *stUpBtn = new QPushButton(ct::i18n::tr("Move Up"), stTab);
    stUpBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *stClearBtn = new QPushButton(ct::i18n::tr("Clear"), stTab);
    stClearBtn->setProperty("variant", QStringLiteral("secondary"));
    stListBtns->addWidget(stAddWinBtn);
    stListBtns->addWidget(stAddFileBtn);
    stListBtns->addWidget(stUpBtn);
    stListBtns->addWidget(stClearBtn);
    stLay->addLayout(stListBtns);

    auto *stCard = new QFrame(stTab);
    stCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *sf = new QFormLayout(stCard);
    ui::bindStandardLayout(sf, false);

    stitchModeCombo_ = new QComboBox(stCard);
    stitchModeCombo_->addItem(ct::i18n::tr("16-bit Industrial Planar Horizontal Stitch (Recommended)"), static_cast<int>(proc::StitchMode::Planar16BitHorizontal));
    stitchModeCombo_->addItem(ct::i18n::tr("16-bit Industrial Planar Vertical Stitch"), static_cast<int>(proc::StitchMode::Planar16BitVertical));
    stitchModeCombo_->addItem(ct::i18n::tr("16-bit Industrial 2D Grid Stitch"), static_cast<int>(proc::StitchMode::Planar16BitGrid));
    stitchModeCombo_->addItem(ct::i18n::tr("OpenCV Stitcher (SCANS Affine Planar)"), static_cast<int>(proc::StitchMode::OpenCvScans));
    stitchModeCombo_->addItem(ct::i18n::tr("OpenCV Stitcher (PANORAMA Perspective)"), static_cast<int>(proc::StitchMode::OpenCvPanorama));
    sf->addRow(ct::i18n::tr("Stitching Mode:"), stitchModeCombo_);

    stitchBlendCombo_ = new QComboBox(stCard);
    stitchBlendCombo_->addItem(ct::i18n::tr("Laplacian Multi-Band Blending (Seamless)"), static_cast<int>(proc::StitchBlendMode::MultiBandLaplacian));
    stitchBlendCombo_->addItem(ct::i18n::tr("Distance-Transform Linear Feathering"), static_cast<int>(proc::StitchBlendMode::Feather));
    sf->addRow(ct::i18n::tr("Seam Blending:"), stitchBlendCombo_);

    auto *stOptRow = new QHBoxLayout;
    stitchOverlapSpin_ = new QDoubleSpinBox(stCard);
    stitchOverlapSpin_->setRange(5.0, 80.0);
    stitchOverlapSpin_->setValue(25.0);
    stitchOverlapSpin_->setSuffix(ct::i18n::tr(" % overlap"));
    stitchGridColsSpin_ = new QSpinBox(stCard);
    stitchGridColsSpin_->setRange(1, 16);
    stitchGridColsSpin_->setValue(2);
    stitchGridColsSpin_->setPrefix(ct::i18n::tr("Grid cols "));
    stitchGainCheck_ = new QCheckBox(ct::i18n::tr("Overlap gain compensation"), stCard);
    stitchGainCheck_->setChecked(true);
    stOptRow->addWidget(stitchOverlapSpin_);
    stOptRow->addWidget(stitchGridColsSpin_);
    stOptRow->addWidget(stitchGainCheck_);
    sf->addRow(ct::i18n::tr("Alignment Options:"), stOptRow);

    auto *manRow = new QHBoxLayout;
    stitchManualCheck_ = new QCheckBox(ct::i18n::tr("Manual Stage Step"), stCard);
    stitchStepXSpin_ = new QDoubleSpinBox(stCard);
    stitchStepXSpin_->setRange(-10000.0, 10000.0);
    stitchStepXSpin_->setPrefix(QStringLiteral("ΔX "));
    stitchStepXSpin_->setSuffix(QStringLiteral(" px"));
    stitchStepYSpin_ = new QDoubleSpinBox(stCard);
    stitchStepYSpin_->setRange(-10000.0, 10000.0);
    stitchStepYSpin_->setPrefix(QStringLiteral("ΔY "));
    stitchStepYSpin_->setSuffix(QStringLiteral(" px"));
    manRow->addWidget(stitchManualCheck_);
    manRow->addWidget(stitchStepXSpin_);
    manRow->addWidget(stitchStepYSpin_);
    sf->addRow(ct::i18n::tr("Known Shift:"), manRow);
    stLay->addWidget(stCard);

    stitchRunBtn_ = new QPushButton(ct::i18n::tr("Run Image Stitching (New Window)"), stTab);
    stitchRunBtn_->setProperty("variant", QStringLiteral("primary"));
    stLay->addWidget(stitchRunBtn_);
    stLay->addStretch(1);
    tabs_->addTab(stTab, ct::i18n::tr("Image Stitching"));

    // ------------------------------------------------------------------------
    // Tab 2: HDR Image Fusion
    // ------------------------------------------------------------------------
    auto *hdrTab = new QWidget(tabs_);
    auto *hdrLay = new QVBoxLayout(hdrTab);
    ui::bindStandardLayout(hdrLay);

    hdrList_ = new QListWidget(hdrTab);
    hdrList_->setMaximumHeight(130);
    hdrLay->addWidget(new QLabel(ct::i18n::tr("Multi-exposure / multi-kV input list (≥2 same-size images):"), hdrTab));
    hdrLay->addWidget(hdrList_);

    auto *hdrListBtns = new QHBoxLayout;
    auto *hdrAddWinBtn = new QPushButton(ct::i18n::tr("Add Open Windows"), hdrTab);
    hdrAddWinBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *hdrAddFileBtn = new QPushButton(ct::i18n::tr("Add Disk Files..."), hdrTab);
    hdrAddFileBtn->setProperty("variant", QStringLiteral("secondary"));
    auto *hdrClearBtn = new QPushButton(ct::i18n::tr("Clear"), hdrTab);
    hdrClearBtn->setProperty("variant", QStringLiteral("secondary"));
    hdrListBtns->addWidget(hdrAddWinBtn);
    hdrListBtns->addWidget(hdrAddFileBtn);
    hdrListBtns->addWidget(hdrClearBtn);
    hdrLay->addLayout(hdrListBtns);

    auto *hdrCard = new QFrame(hdrTab);
    hdrCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *hf = new QFormLayout(hdrCard);
    ui::bindStandardLayout(hf, false);

    hdrModeCombo_ = new QComboBox(hdrCard);
    hdrModeCombo_->addItem(ct::i18n::tr("16-bit Industrial Linear Radiance Weighted Fusion (Recommended)"), static_cast<int>(proc::HdrFusionMode::IndustrialLinear16Bit));
    hdrModeCombo_->addItem(ct::i18n::tr("OpenCV Mertens Exposure Fusion"), static_cast<int>(proc::HdrFusionMode::MertensExposureFusion));
    hf->addRow(ct::i18n::tr("Fusion Algorithm:"), hdrModeCombo_);

    hdrToneCombo_ = new QComboBox(hdrCard);
    hdrToneCombo_->addItem(ct::i18n::tr("Logarithmic Dynamic Compression (Log)"), static_cast<int>(proc::HdrToneCurve::LogCompress));
    hdrToneCombo_->addItem(ct::i18n::tr("Linear Dynamic Range Mapping"), static_cast<int>(proc::HdrToneCurve::LinearStretch));
    hdrToneCombo_->addItem(ct::i18n::tr("Reinhard Tone Mapping"), static_cast<int>(proc::HdrToneCurve::Reinhard));
    hdrToneCombo_->addItem(ct::i18n::tr("Drago Adaptive Log Compression"), static_cast<int>(proc::HdrToneCurve::Drago));
    hf->addRow(ct::i18n::tr("Tone Mapping:"), hdrToneCombo_);

    auto *hdrParamRow = new QHBoxLayout;
    hdrDarkSpin_ = new QDoubleSpinBox(hdrCard);
    hdrDarkSpin_->setRange(0.0, 0.30);
    hdrDarkSpin_->setSingleStep(0.01);
    hdrDarkSpin_->setValue(0.02);
    hdrDarkSpin_->setPrefix(ct::i18n::tr("Dark "));
    hdrSatSpin_ = new QDoubleSpinBox(hdrCard);
    hdrSatSpin_->setRange(0.60, 1.00);
    hdrSatSpin_->setSingleStep(0.02);
    hdrSatSpin_->setValue(0.96);
    hdrSatSpin_->setPrefix(ct::i18n::tr("Sat "));
    hdrGammaSpin_ = new QDoubleSpinBox(hdrCard);
    hdrGammaSpin_->setRange(0.20, 4.00);
    hdrGammaSpin_->setSingleStep(0.10);
    hdrGammaSpin_->setValue(1.00);
    hdrGammaSpin_->setPrefix(ct::i18n::tr("Strength "));
    hdrParamRow->addWidget(hdrDarkSpin_);
    hdrParamRow->addWidget(hdrSatSpin_);
    hdrParamRow->addWidget(hdrGammaSpin_);
    hf->addRow(ct::i18n::tr("Weights & Curve:"), hdrParamRow);
    hdrLay->addWidget(hdrCard);

    hdrRunBtn_ = new QPushButton(ct::i18n::tr("Run HDR Fusion (New Window)"), hdrTab);
    hdrRunBtn_->setProperty("variant", QStringLiteral("primary"));
    hdrLay->addWidget(hdrRunBtn_);
    hdrLay->addStretch(1);
    tabs_->addTab(hdrTab, ct::i18n::tr("HDR Image Fusion"));

    root->addWidget(tabs_, 1);

    auto *bottomRow = new QHBoxLayout;
    statusLabel_ = new QLabel(
        proc::isItkBackendAvailable()
            ? ct::i18n::tr("Ready · ITK 5.4 and OpenCV 4.12 backends enabled")
            : ct::i18n::tr("Ready · Note: ITK backend disabled"),
        this);
    statusLabel_->setObjectName(QStringLiteral("PanelNote"));
    statusLabel_->setWordWrap(true);
    cancelBtn_ = new QPushButton(ct::i18n::tr("Cancel"), this);
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));
    cancelBtn_->setEnabled(false);
    auto *sendToBatchBtn = new QPushButton(QCoreApplication::translate("CtStudio", "Send to Batch Center…"), this);
    sendToBatchBtn->setProperty("variant", QStringLiteral("secondary"));
    sendToBatchBtn->setToolTip(QCoreApplication::translate(
        "CtStudio", "Transfer current registration / stitching / HDR settings and inputs into Batch Processing Center"));
    bottomRow->addWidget(statusLabel_, 1);
    bottomRow->addWidget(sendToBatchBtn);
    bottomRow->addWidget(cancelBtn_);
    root->addLayout(bottomRow);

    connect(sendToBatchBtn, &QPushButton::clicked, this, [this]() {
        if (!onSendToBatchRequested) return;
        proc::BatchProcessingPlan plan;
        plan.directory = AppSettings::instance().exportDirectory();
        plan.extension = QStringLiteral("tif");
        auto resolvePathFromWindow = [this](const QString &winId) -> QString {
            if (!openWindowsGetter_) return {};
            for (const auto &e : openWindowsGetter_()) {
                if (e.id == winId && e.window && !e.window->sourcePath().isEmpty())
                    return e.window->sourcePath();
            }
            return {};
        };
        const int tab = tabs_ ? tabs_->currentIndex() : 0;
        if (tab == 0) {
            plan.combine = proc::Combine::Register;
            plan.regTransform = regTransformCombo_->currentData().toInt();
            plan.regMetric = regMetricCombo_->currentData().toInt();
            plan.regMaxIterations = regItersSpin_->value();
            plan.regPyramidLevels = regLevelsSpin_->value();
            plan.regOutputMode = regCompareCombo_->currentData().toInt();
            QString fixPath = regFixedFileEdit_->text().trimmed();
            if (fixPath.isEmpty()) fixPath = resolvePathFromWindow(regFixedCombo_->currentData().toString());
            plan.fixedReferencePath = fixPath;
            QString movPath = regMovingFileEdit_->text().trimmed();
            if (movPath.isEmpty()) movPath = resolvePathFromWindow(regMovingCombo_->currentData().toString());
            if (!movPath.isEmpty()) plan.inputs << movPath;
        } else if (tab == 1) {
            plan.combine = proc::Combine::Stitch;
            plan.stitchMode = stitchModeCombo_->currentData().toInt();
            plan.stitchBlendMode = stitchBlendCombo_->currentData().toInt();
            plan.columns = stitchGridColsSpin_->value();
            plan.stitchOverlapRatio = stitchOverlapSpin_->value() * 0.01;
            plan.stitchGainComp = stitchGainCheck_->isChecked();
            plan.stitchUseManualStep = stitchManualCheck_->isChecked();
            plan.stitchManualStepX = qRound(stitchStepXSpin_->value());
            plan.stitchManualStepY = qRound(stitchStepYSpin_->value());
            for (const auto &it : stitchItems_) {
                const QString p = it.isFile ? it.filePath : resolvePathFromWindow(it.windowId);
                if (!p.isEmpty()) plan.inputs << p;
            }
        } else {
            plan.combine = proc::Combine::Hdr;
            plan.hdrMode = hdrModeCombo_->currentData().toInt();
            plan.hdrToneCurve = hdrToneCombo_->currentData().toInt();
            plan.hdrDarkFloor = hdrDarkSpin_->value();
            plan.hdrSatCeil = hdrSatSpin_->value();
            plan.hdrToneGamma = hdrGammaSpin_->value();
            for (const auto &it : hdrItems_) {
                const QString p = it.isFile ? it.filePath : resolvePathFromWindow(it.windowId);
                if (!p.isEmpty()) plan.inputs << p;
            }
        }
        onSendToBatchRequested(plan);
    });

    // Wire actions
    connect(fixBrowse, &QPushButton::clicked, this, [this]() {
        const QString p = QFileDialog::getOpenFileName(
            this, ct::i18n::tr("Select Fixed Image"), AppSettings::instance().lastImageDirectory(),
            io::openImageDialogFilter());
        if (!p.isEmpty()) regFixedFileEdit_->setText(p);
    });
    connect(movBrowse, &QPushButton::clicked, this, [this]() {
        const QString p = QFileDialog::getOpenFileName(
            this, ct::i18n::tr("Select Moving Image"), AppSettings::instance().lastImageDirectory(),
            io::openImageDialogFilter());
        if (!p.isEmpty()) regMovingFileEdit_->setText(p);
    });
    connect(regRunBtn_, &QPushButton::clicked, this, &MultiImageStudioDialog::runRegistration);
    connect(regCompareCombo_, &QComboBox::currentIndexChanged, this, [this](int) {
        updateRegComparisonPreview();
    });
    connect(regOpenNewBtn_, &QPushButton::clicked, this, [this]() { commitRegOutputToWindow(true); });
    connect(regApplyActiveBtn_, &QPushButton::clicked, this, [this]() { commitRegOutputToWindow(false); });

    connect(stAddWinBtn, &QPushButton::clicked, this, [this]() { addInputsFromOpenWindows(stitchList_, stitchItems_); });
    connect(stAddFileBtn, &QPushButton::clicked, this, [this]() { addInputsFromFiles(stitchList_, stitchItems_); });
    connect(stUpBtn, &QPushButton::clicked, this, [this]() {
        const int r = stitchList_->currentRow();
        if (r > 0 && r < static_cast<int>(stitchItems_.size())) {
            std::swap(stitchItems_[static_cast<std::size_t>(r)], stitchItems_[static_cast<std::size_t>(r - 1)]);
            refreshInputListWidget(stitchList_, stitchItems_);
            stitchList_->setCurrentRow(r - 1);
        }
    });
    connect(stClearBtn, &QPushButton::clicked, this, [this]() {
        stitchItems_.clear();
        refreshInputListWidget(stitchList_, stitchItems_);
    });
    connect(stitchRunBtn_, &QPushButton::clicked, this, &MultiImageStudioDialog::runStitching);

    connect(hdrAddWinBtn, &QPushButton::clicked, this, [this]() { addInputsFromOpenWindows(hdrList_, hdrItems_); });
    connect(hdrAddFileBtn, &QPushButton::clicked, this, [this]() { addInputsFromFiles(hdrList_, hdrItems_); });
    connect(hdrClearBtn, &QPushButton::clicked, this, [this]() {
        hdrItems_.clear();
        refreshInputListWidget(hdrList_, hdrItems_);
    });
    connect(hdrRunBtn_, &QPushButton::clicked, this, &MultiImageStudioDialog::runHdrFusion);
    connect(cancelBtn_, &QPushButton::clicked, this, [this]() { stopWorker(); });

    studioInstanceId_ = imaging::ImageProcessingRuntime::allocateDocumentInstanceId();
    syncOpenWindows();
}

MultiImageStudioDialog::~MultiImageStudioDialog() {
    activeJobId_ = 0;
    if (activeTaskId_ != 0 && onTaskFinish) {
        onTaskFinish(activeTaskId_);
        activeTaskId_ = 0;
    }
    imaging::ImageProcessingRuntime::instance().unregisterDocument(studioInstanceId_);
}

void MultiImageStudioDialog::stopWorker() {
    activeJobId_ = 0;
    if (activeTaskId_ != 0 && onTaskFinish) {
        onTaskFinish(activeTaskId_);
        activeTaskId_ = 0;
    }
    imaging::ImageProcessingRuntime::instance().cancelDocumentJobs(studioInstanceId_);
    cancelBtn_->setEnabled(false);
    regRunBtn_->setEnabled(true);
    stitchRunBtn_->setEnabled(true);
    hdrRunBtn_->setEnabled(true);
}

void MultiImageStudioDialog::selectTab(int index) {
    if (tabs_ && index >= 0 && index < tabs_->count()) tabs_->setCurrentIndex(index);
}

void MultiImageStudioDialog::syncOpenWindows() {
    const auto prevFix = regFixedCombo_->currentData().toString();
    const auto prevMov = regMovingCombo_->currentData().toString();
    const QSignalBlocker b1(regFixedCombo_);
    const QSignalBlocker b2(regMovingCombo_);
    regFixedCombo_->clear();
    regMovingCombo_->clear();
    if (openWindowsGetter_) {
        for (const auto &w : openWindowsGetter_()) {
            if (w.window && w.window->hasImage()) {
                regFixedCombo_->addItem(w.title, w.id);
                regMovingCombo_->addItem(w.title, w.id);
            }
        }
    }
    const int fi = regFixedCombo_->findData(prevFix);
    if (fi >= 0) regFixedCombo_->setCurrentIndex(fi);
    const int mi = regMovingCombo_->findData(prevMov);
    if (mi >= 0) regMovingCombo_->setCurrentIndex(mi);
    else if (regMovingCombo_->count() >= 2) regMovingCombo_->setCurrentIndex(1);
}

cv::Mat MultiImageStudioDialog::resolveInputMat(const InputItem &item, QString *error) const {
    if (item.isFile) {
        io::LoadedCtImage loaded;
        if (!io::loadCtImageFile(item.filePath, &loaded, error) || loaded.image.isNull()) return {};
        return proc::qImageToCvMatCopy(loaded.image);
    }
    if (openWindowsGetter_) {
        for (const auto &w : openWindowsGetter_()) {
            if (w.id == item.windowId && w.window && w.window->hasImage()) {
                return proc::qImageToCvMatCopy(w.window->canvas()->workingImage());
            }
        }
    }
    if (error) *error = ct::i18n::tr("Image window is closed or empty: %1").arg(item.label);
    return {};
}

void MultiImageStudioDialog::addInputsFromOpenWindows(QListWidget *list, std::vector<InputItem> &store) {
    if (!openWindowsGetter_) return;
    for (const auto &w : openWindowsGetter_()) {
        if (!w.window || !w.window->hasImage()) continue;
        bool exists = false;
        for (const auto &it : store) {
            if (!it.isFile && it.windowId == w.id) { exists = true; break; }
        }
        if (!exists) {
            store.push_back({ct::i18n::tr("[Window] %1").arg(w.title), false, {}, w.id});
        }
    }
    refreshInputListWidget(list, store);
}

void MultiImageStudioDialog::addInputsFromFiles(QListWidget *list, std::vector<InputItem> &store) {
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, ct::i18n::tr("Select Image Files (Multi-Select)"),
        AppSettings::instance().lastImageDirectory(), io::openImageDialogFilter());
    for (const auto &p : paths) {
        store.push_back({ct::i18n::tr("[File] %1").arg(QFileInfo(p).fileName()), true, p, {}});
    }
    refreshInputListWidget(list, store);
}

void MultiImageStudioDialog::refreshInputListWidget(QListWidget *list, const std::vector<InputItem> &store) {
    list->clear();
    for (const auto &it : store) list->addItem(it.label);
}

void MultiImageStudioDialog::runRegistration() {
    if (imaging::ImageProcessingRuntime::instance().isDocumentBusy(studioInstanceId_)) return;
    InputItem fixItem, movItem;
    if (!regFixedFileEdit_->text().trimmed().isEmpty()) {
        fixItem = {regFixedFileEdit_->text().trimmed(), true, regFixedFileEdit_->text().trimmed(), {}};
    } else if (regFixedCombo_->currentIndex() >= 0) {
        fixItem = {regFixedCombo_->currentText(), false, {}, regFixedCombo_->currentData().toString()};
    }
    if (!regMovingFileEdit_->text().trimmed().isEmpty()) {
        movItem = {regMovingFileEdit_->text().trimmed(), true, regMovingFileEdit_->text().trimmed(), {}};
    } else if (regMovingCombo_->currentIndex() >= 0) {
        movItem = {regMovingCombo_->currentText(), false, {}, regMovingCombo_->currentData().toString()};
    }

    // Snapshot window buffers on UI thread; defer disk file decoding to worker thread (P1-24).
    struct PreparedInput {
        QString label;
        bool isFile = false;
        QString filePath;
        imaging::ImageBuffer buffer;
    };
    auto prepareOne = [this](const InputItem &item, QString *err) -> std::optional<PreparedInput> {
        PreparedInput p;
        p.label = item.label;
        p.isFile = item.isFile;
        p.filePath = item.filePath;
        if (item.isFile) {
            if (item.filePath.isEmpty()) {
                if (err) *err = ct::i18n::tr("Input file path is empty");
                return std::nullopt;
            }
            return p;
        }
        if (openWindowsGetter_) {
            for (const auto &w : openWindowsGetter_()) {
                if (w.id == item.windowId && w.window && w.window->hasImage() && w.window->document()) {
                    p.buffer = w.window->document()->workingBuffer();
                    return p;
                }
            }
        }
        if (err) *err = ct::i18n::tr("Image window is closed or empty: %1").arg(item.label);
        return std::nullopt;
    };

    QString err;
    auto fixPrep = prepareOne(fixItem, &err);
    if (!fixPrep) { statusLabel_->setText(ct::i18n::tr("Invalid fixed image: ") + err); return; }
    auto movPrep = prepareOne(movItem, &err);
    if (!movPrep) { statusLabel_->setText(ct::i18n::tr("Invalid moving image: ") + err); return; }

    proc::RegistrationOptions opts;
    opts.transform = static_cast<proc::RegistrationTransformKind>(regTransformCombo_->currentData().toInt());
    opts.metric = static_cast<proc::RegistrationMetricKind>(regMetricCombo_->currentData().toInt());
    opts.maxIterations = regItersSpin_->value();
    opts.pyramidLevels = regLevelsSpin_->value();

    cancelBtn_->setEnabled(true);
    regRunBtn_->setEnabled(false);
    statusLabel_->setText(ct::i18n::tr("Computing ITK multi-resolution registration..."));

    struct RegJobPayload {
        cv::Mat fixed;
        proc::RegistrationResult res;
    };
    QPointer<MultiImageStudioDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = QStringLiteral("studio.multi_image");
    sub.documentInstanceId = studioInstanceId_;
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) guard->onTaskUpdate(*taskIdBox, pct, QString());
    };
    sub.work = [fixPrep = *fixPrep, movPrep = *movPrep, opts](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        auto decodeOne = [](const PreparedInput &p, QString *e) -> cv::Mat {
            if (p.isFile) {
                io::LoadedCtImage loaded;
                if (!io::loadCtImageFile(p.filePath, &loaded, e) || loaded.image.isNull()) return {};
                return proc::qImageToCvMatCopy(loaded.image);
            }
            return p.buffer.isNull() ? cv::Mat() : p.buffer.readOnlyMatView().clone();
        };
        QString loadErr;
        cv::Mat fixed = decodeOne(fixPrep, &loadErr);
        if (fixed.empty()) {
            out.ok = false;
            out.errorMessage = ct::i18n::tr("Failed to decode fixed image: ") + loadErr;
            return;
        }
        if (ctx.isCanceled()) {
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            return;
        }
        cv::Mat moving = decodeOne(movPrep, &loadErr);
        if (moving.empty()) {
            out.ok = false;
            out.errorMessage = ct::i18n::tr("Failed to decode moving image: ") + loadErr;
            return;
        }
        auto payload = std::make_shared<RegJobPayload>();
        payload->fixed = fixed;
        payload->res = proc::registerImagesItk(fixed, moving, opts, ctx.toFilterContext());
        if (ctx.isCanceled() || payload->res.canceled) {
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = ct::i18n::tr("ITK registration canceled");
            return;
        }
        out.ok = payload->res.ok;
        out.errorMessage = payload->res.errorMessage;
        out.payload = std::move(payload);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        if (guard->activeTaskId_ == *taskIdBox) guard->activeTaskId_ = 0;
        if (guard->activeJobId_ != out.jobId) return;
        guard->activeJobId_ = 0;
        guard->cancelBtn_->setEnabled(false);
        guard->regRunBtn_->setEnabled(true);
        if (out.ok && !out.canceled && out.payload) {
            const auto payload = std::static_pointer_cast<RegJobPayload>(out.payload);
            guard->lastRegFixed_ = payload->fixed;
            guard->lastRegAligned_ = payload->res.alignedMat;
            guard->lastRegSummary_ = payload->res.summary;
            guard->regOpenNewBtn_->setEnabled(true);
            guard->regApplyActiveBtn_->setEnabled(true);
            guard->updateRegComparisonPreview();
            guard->statusLabel_->setText(payload->res.summary);
        } else {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("Registration canceled") : out.errorMessage);
        }
        if (guard->onStatusFeedback) {
            guard->onStatusFeedback(guard->statusLabel_->text(), !out.ok && !out.canceled);
        }
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (!handle.valid()) {
        cancelBtn_->setEnabled(false);
        regRunBtn_->setEnabled(true);
        statusLabel_->setText(ct::i18n::tr("Unable to start registration task"));
        return;
    }
    activeJobId_ = handle.jobId;
    *taskIdBox = onTaskBegin
                     ? onTaskBegin(ct::i18n::tr("Image Registration"), 5, [guard]() { if (guard) guard->stopWorker(); })
                     : 0;
    activeTaskId_ = *taskIdBox;
}

void MultiImageStudioDialog::updateRegComparisonPreview() {
    if (lastRegFixed_.empty() || lastRegAligned_.empty()) return;
    const auto kind = static_cast<proc::RegistrationComparisonKind>(regCompareCombo_->currentData().toInt());
    const QImage cmp = proc::buildRegistrationComparison(lastRegFixed_, lastRegAligned_, kind);
    if (!cmp.isNull()) {
        regPreviewLabel_->setPixmap(
            QPixmap::fromImage(cmp).scaled(regPreviewLabel_->size() - QSize(8, 8),
                                           Qt::KeepAspectRatio, Qt::SmoothTransformation));
    }
}

void MultiImageStudioDialog::commitRegOutputToWindow(bool openNew) {
    if (lastRegFixed_.empty() || lastRegAligned_.empty()) return;
    const auto kind = static_cast<proc::RegistrationComparisonKind>(regCompareCombo_->currentData().toInt());
    const QImage outImg = openNew
                              ? proc::buildRegistrationComparison(lastRegFixed_, lastRegAligned_, kind)
                              : proc::cvMatToQImageCopy(lastRegAligned_);
    if (openNew && createWindowCb_) {
        createWindowCb_(outImg, ct::i18n::tr("Registered · %1").arg(regCompareCombo_->currentText().section(QStringLiteral("（"), 0, 0)),
                        lastRegSummary_);
    } else if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
        if (win->hasImage() &&
            win->canvas()->imageSize().width() == lastRegAligned_.cols &&
            win->canvas()->imageSize().height() == lastRegAligned_.rows) {
            win->commitExternalResultUndoable(outImg, ct::i18n::tr("ITK Image Registration"), lastRegSummary_);
        } else if (createWindowCb_) {
            createWindowCb_(outImg, ct::i18n::tr("ITK Aligned Image"), lastRegSummary_);
        }
    }
}

void MultiImageStudioDialog::runStitching() {
    if (imaging::ImageProcessingRuntime::instance().isDocumentBusy(studioInstanceId_)) return;
    if (stitchItems_.size() < 2) {
        statusLabel_->setText(ct::i18n::tr("Please add at least 2 images to stitch"));
        return;
    }
    struct PreparedStitchInput {
        QString label;
        bool isFile = false;
        QString filePath;
        imaging::ImageBuffer buffer;
    };
    std::vector<PreparedStitchInput> prepared;
    prepared.reserve(stitchItems_.size());
    for (const auto &it : stitchItems_) {
        PreparedStitchInput p;
        p.label = it.label;
        p.isFile = it.isFile;
        p.filePath = it.filePath;
        if (!it.isFile) {
            bool found = false;
            if (openWindowsGetter_) {
                for (const auto &w : openWindowsGetter_()) {
                    if (w.id == it.windowId && w.window && w.window->hasImage() && w.window->document()) {
                        p.buffer = w.window->document()->workingBuffer();
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                statusLabel_->setText(ct::i18n::tr("Image window is closed or empty: %1").arg(it.label));
                return;
            }
        }
        prepared.push_back(std::move(p));
    }
    proc::StitchOptions opts;
    opts.mode = static_cast<proc::StitchMode>(stitchModeCombo_->currentData().toInt());
    opts.blendMode = static_cast<proc::StitchBlendMode>(stitchBlendCombo_->currentData().toInt());
    opts.gridCols = stitchGridColsSpin_->value();
    opts.overlapHintRatio = stitchOverlapSpin_->value() * 0.01;
    opts.gainCompensation = stitchGainCheck_->isChecked();
    opts.useManualStep = stitchManualCheck_->isChecked();
    opts.manualStepX = stitchStepXSpin_->value();
    opts.manualStepY = stitchStepYSpin_->value();

    cancelBtn_->setEnabled(true);
    stitchRunBtn_->setEnabled(false);
    statusLabel_->setText(ct::i18n::tr("Running image stitching..."));

    QPointer<MultiImageStudioDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = QStringLiteral("studio.multi_image");
    sub.documentInstanceId = studioInstanceId_;
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) guard->onTaskUpdate(*taskIdBox, pct, QString());
    };
    sub.work = [prepared = std::move(prepared), opts](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        std::vector<cv::Mat> frames;
        frames.reserve(prepared.size());
        for (const auto &p : prepared) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            if (p.isFile) {
                io::LoadedCtImage loaded;
                QString err;
                if (!io::loadCtImageFile(p.filePath, &loaded, &err) || loaded.image.isNull()) {
                    out.ok = false;
                    out.errorMessage = err.isEmpty() ? ct::i18n::tr("Failed to decode input image: %1").arg(p.label) : err;
                    return;
                }
                frames.push_back(proc::qImageToCvMatCopy(loaded.image));
            } else {
                frames.push_back(p.buffer.readOnlyMatView().clone());
            }
        }
        auto res = std::make_shared<proc::FilterExecutionResult>(
            proc::stitchImages(frames, opts, ctx.toFilterContext()));
        if (ctx.isCanceled() || res->canceled) {
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = ct::i18n::tr("Image stitching canceled");
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        if (guard->activeTaskId_ == *taskIdBox) guard->activeTaskId_ = 0;
        if (guard->activeJobId_ != out.jobId) return;
        guard->activeJobId_ = 0;
        guard->cancelBtn_->setEnabled(false);
        guard->stitchRunBtn_->setEnabled(true);
        if (out.ok && !out.canceled && out.payload) {
            const auto res = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
            guard->statusLabel_->setText(res.summary);
            if (guard->createWindowCb_) {
                guard->createWindowCb_(res.outputImage, ct::i18n::tr("Stitched Result"), res.summary);
            }
        } else {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("Image stitching canceled") : out.errorMessage);
        }
        if (guard->onStatusFeedback) {
            guard->onStatusFeedback(guard->statusLabel_->text(), !out.ok && !out.canceled);
        }
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (!handle.valid()) {
        cancelBtn_->setEnabled(false);
        stitchRunBtn_->setEnabled(true);
        statusLabel_->setText(ct::i18n::tr("Unable to start image stitching task"));
        return;
    }
    activeJobId_ = handle.jobId;
    *taskIdBox = onTaskBegin
                     ? onTaskBegin(ct::i18n::tr("Image Stitching"), 5, [guard]() { if (guard) guard->stopWorker(); })
                     : 0;
    activeTaskId_ = *taskIdBox;
}

void MultiImageStudioDialog::runHdrFusion() {
    if (imaging::ImageProcessingRuntime::instance().isDocumentBusy(studioInstanceId_)) return;
    if (hdrItems_.size() < 2) {
        statusLabel_->setText(ct::i18n::tr("Please add at least 2 same-size images with different exposure/kV"));
        return;
    }
    struct PreparedHdrInput {
        QString label;
        bool isFile = false;
        QString filePath;
        imaging::ImageBuffer buffer;
    };
    std::vector<PreparedHdrInput> prepared;
    prepared.reserve(hdrItems_.size());
    for (const auto &it : hdrItems_) {
        PreparedHdrInput p;
        p.label = it.label;
        p.isFile = it.isFile;
        p.filePath = it.filePath;
        if (!it.isFile) {
            bool found = false;
            if (openWindowsGetter_) {
                for (const auto &w : openWindowsGetter_()) {
                    if (w.id == it.windowId && w.window && w.window->hasImage() && w.window->document()) {
                        p.buffer = w.window->document()->workingBuffer();
                        found = true;
                        break;
                    }
                }
            }
            if (!found) {
                statusLabel_->setText(ct::i18n::tr("Image window is closed or empty: %1").arg(it.label));
                return;
            }
        }
        prepared.push_back(std::move(p));
    }
    proc::HdrFusionOptions opts;
    opts.mode = static_cast<proc::HdrFusionMode>(hdrModeCombo_->currentData().toInt());
    opts.toneCurve = static_cast<proc::HdrToneCurve>(hdrToneCombo_->currentData().toInt());
    opts.darkFloorNorm = hdrDarkSpin_->value();
    opts.saturationCeilNorm = hdrSatSpin_->value();
    opts.toneGamma = hdrGammaSpin_->value();

    cancelBtn_->setEnabled(true);
    hdrRunBtn_->setEnabled(false);
    statusLabel_->setText(ct::i18n::tr("Running HDR multi-exposure fusion..."));

    QPointer<MultiImageStudioDialog> guard(this);
    auto taskIdBox = std::make_shared<quint64>(0);
    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::HeavyOffline;
    sub.documentId = QStringLiteral("studio.multi_image");
    sub.documentInstanceId = studioInstanceId_;
    sub.receiver = this;
    sub.onProgress = [guard, taskIdBox](int pct) {
        if (guard && *taskIdBox != 0 && guard->onTaskUpdate) guard->onTaskUpdate(*taskIdBox, pct, QString());
    };
    sub.work = [prepared = std::move(prepared), opts](
                   const imaging::JobExecutionContext &ctx, imaging::JobOutcome &out) {
        std::vector<cv::Mat> frames;
        frames.reserve(prepared.size());
        for (const auto &p : prepared) {
            if (ctx.isCanceled()) {
                out.canceled = true;
                out.errorKind = imaging::JobErrorKind::Canceled;
                return;
            }
            if (p.isFile) {
                io::LoadedCtImage loaded;
                QString err;
                if (!io::loadCtImageFile(p.filePath, &loaded, &err) || loaded.image.isNull()) {
                    out.ok = false;
                    out.errorMessage = err.isEmpty() ? ct::i18n::tr("Failed to decode input image: %1").arg(p.label) : err;
                    return;
                }
                frames.push_back(proc::qImageToCvMatCopy(loaded.image));
            } else {
                frames.push_back(p.buffer.readOnlyMatView().clone());
            }
        }
        auto res = std::make_shared<proc::FilterExecutionResult>(
            proc::fuseHdrImages(frames, opts, ctx.toFilterContext()));
        if (ctx.isCanceled() || res->canceled) {
            out.ok = false;
            out.canceled = true;
            out.errorKind = imaging::JobErrorKind::Canceled;
            out.errorMessage = ct::i18n::tr("HDR fusion canceled");
            return;
        }
        out.ok = res->ok;
        out.errorMessage = res->errorMessage;
        out.payload = std::move(res);
    };
    sub.onCompleted = [guard, taskIdBox, finishCb = onTaskFinish](const imaging::JobOutcome &out) {
        if (*taskIdBox != 0 && finishCb) finishCb(*taskIdBox);
        if (!guard) return;
        if (guard->activeTaskId_ == *taskIdBox) guard->activeTaskId_ = 0;
        if (guard->activeJobId_ != out.jobId) return;
        guard->activeJobId_ = 0;
        guard->cancelBtn_->setEnabled(false);
        guard->hdrRunBtn_->setEnabled(true);
        if (out.ok && !out.canceled && out.payload) {
            const auto res = *std::static_pointer_cast<proc::FilterExecutionResult>(out.payload);
            guard->statusLabel_->setText(res.summary);
            if (guard->createWindowCb_) {
                guard->createWindowCb_(res.outputImage, ct::i18n::tr("HDR Fusion Result"), res.summary);
            }
        } else {
            guard->statusLabel_->setText(out.errorMessage.isEmpty() ? ct::i18n::tr("HDR fusion canceled") : out.errorMessage);
        }
        if (guard->onStatusFeedback) {
            guard->onStatusFeedback(guard->statusLabel_->text(), !out.ok && !out.canceled);
        }
    };
    const auto handle = imaging::ImageProcessingRuntime::instance().submit(std::move(sub));
    if (!handle.valid()) {
        cancelBtn_->setEnabled(false);
        hdrRunBtn_->setEnabled(true);
        statusLabel_->setText(ct::i18n::tr("Unable to start HDR fusion task"));
        return;
    }
    activeJobId_ = handle.jobId;
    *taskIdBox = onTaskBegin
                     ? onTaskBegin(ct::i18n::tr("HDR Fusion"), 5, [guard]() { if (guard) guard->stopWorker(); })
                     : 0;
    activeTaskId_ = *taskIdBox;
}

} // namespace ct
