#include "ui/components/UiPrimitives.h"
#include "i18n/TranslatorLoader.h"
#include "ui/dialogs/ImageToolDialogs.h"

#include "AppSettings.h"
#include "ui/windows/ImageWindow.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"
#include "processing/ProcessingPresetStore.h"

#include <QCheckBox>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QFileDialog>
#include <QSaveFile>
#include <QFormLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QHideEvent>
#include <QImageReader>
#include <QInputDialog>
#include <QLabel>
#include <QLineEdit>
#include <QProgressBar>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QTimer>
#include <QVBoxLayout>

#include <algorithm>

namespace ct {

// ============================================================================
// FilterParameterDialog (Dynamic Schema-Driven Floating Tool Window)
// ============================================================================

FilterParameterDialog::FilterParameterDialog(
    std::function<ImageWindow *()> activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("FilterParameterDialog"));
    setWindowTitle(ct::i18n::tr("Image Processing Parameters"));
    setMinimumWidth(450);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    titleLabel_ = new QLabel(ct::i18n::tr("Denoising Algorithm"), this);
    titleLabel_->setObjectName(QStringLiteral("PanelTitle"));
    descLabel_ = new QLabel(this);
    descLabel_->setObjectName(QStringLiteral("PanelNote"));
    descLabel_->setWordWrap(true);
    targetWindowLabel_ = new QLabel(this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));

    auto *headRow = new QHBoxLayout;
    headRow->addWidget(titleLabel_, 1);
    headRow->addWidget(targetWindowLabel_);
    root->addLayout(headRow);
    root->addWidget(descLabel_);

    auto *card = new QFrame(this);
    card->setObjectName(QStringLiteral("SettingsCard"));
    auto *cardLayout = new QVBoxLayout(card);
    ui::bindStandardLayout(cardLayout);

    // Single-algorithm named preset bar (Layer 1 presets)
    auto *presetRow = new QHBoxLayout;
    presetRow->setSpacing(6);
    auto *presetLbl = new QLabel(ct::i18n::tr("Parameter Preset:"), card);
    presetLbl->setSizePolicy(QSizePolicy::Fixed, QSizePolicy::Preferred);
    presetCombo_ = new QComboBox(card);
    presetCombo_->setMinimumWidth(84);
    presetCombo_->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    savePresetBtn_ = new QPushButton(ct::i18n::tr("Save"), card);
    savePresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    savePresetBtn_->setProperty("sizeVariant", QStringLiteral("compact"));
    ui::repolishWidget(savePresetBtn_);
    deletePresetBtn_ = new QPushButton(ct::i18n::tr("Delete"), card);
    deletePresetBtn_->setProperty("variant", QStringLiteral("secondary"));
    deletePresetBtn_->setProperty("sizeVariant", QStringLiteral("compact"));
    ui::repolishWidget(deletePresetBtn_);
    resetDefaultBtn_ = new QPushButton(ct::i18n::tr("Default"), card);
    resetDefaultBtn_->setProperty("variant", QStringLiteral("secondary"));
    resetDefaultBtn_->setProperty("sizeVariant", QStringLiteral("compact"));
    ui::repolishWidget(resetDefaultBtn_);
    presetRow->addWidget(presetLbl);
    presetRow->addWidget(presetCombo_, 1);
    presetRow->addWidget(savePresetBtn_);
    presetRow->addWidget(deletePresetBtn_);
    presetRow->addWidget(resetDefaultBtn_);
    cardLayout->addLayout(presetRow);
    cardLayout->addWidget(ui::createDividerLine(card));

    formContainer_ = new QWidget(card);
    paramForm_ = new QFormLayout(formContainer_);
    paramForm_->setContentsMargins(0, 0, 0, 0);
    paramForm_->setSpacing(8);
    cardLayout->addWidget(formContainer_);

    applyOnRawCheck_ = new QCheckBox(ct::i18n::tr("Apply on original image (recommended to avoid cumulative distortion)"), card);
    applyOnRawCheck_->setChecked(AppSettings::instance().defaultApplyOnRaw());
    cardLayout->addWidget(applyOnRawCheck_);

    livePreviewCheck_ = new QCheckBox(ct::i18n::tr("Live preview while adjusting parameters"), card);
    livePreviewCheck_->setObjectName(QStringLiteral("FilterLivePreviewCheck"));
    livePreviewCheck_->setChecked(AppSettings::instance().filterLivePreview());
    cardLayout->addWidget(livePreviewCheck_);

    livePreviewTimer_ = new QTimer(this);
    livePreviewTimer_->setSingleShot(true);
    livePreviewTimer_->setInterval(220);
    connect(livePreviewTimer_, &QTimer::timeout, this, &FilterParameterDialog::runLivePreview);
    connect(livePreviewCheck_, &QCheckBox::toggled, this, [this](bool enabled) {
        if (enabled) scheduleLivePreview();
        else cancelLivePreview();
        syncButtons();
    });
    connect(applyOnRawCheck_, &QCheckBox::toggled, this,
            [this]() { scheduleLivePreview(); });
    root->addWidget(card);

    // Extra controls shown ONLY for Temporal Multi-Frame Recursive Filter
    temporalBox_ = new QFrame(this);
    temporalBox_->setObjectName(QStringLiteral("SettingsCard"));
    auto *tLay = new QVBoxLayout(temporalBox_);
    ui::bindStandardLayout(tLay);
    liveRecursiveCheck_ = new QCheckBox(
        ct::i18n::tr("Enable recursive filtering on active live acquisition stream"), temporalBox_);
    tLay->addWidget(liveRecursiveCheck_);
    auto *tBtnRow = new QHBoxLayout;
    resetLiveBtn_ = new QPushButton(ct::i18n::tr("Reset Live History"), temporalBox_);
    resetLiveBtn_->setProperty("variant", QStringLiteral("secondary"));
    offlineStackBtn_ = new QPushButton(ct::i18n::tr("Select Multi-Frame Image Files..."), temporalBox_);
    offlineStackBtn_->setProperty("variant", QStringLiteral("secondary"));
    tBtnRow->addWidget(resetLiveBtn_);
    tBtnRow->addWidget(offlineStackBtn_);
    tLay->addLayout(tBtnRow);
    temporalBox_->setVisible(false);
    root->addWidget(temporalBox_);

    resultLabel_ = new QLabel(ct::i18n::tr("Ready"), this);
    resultLabel_->setObjectName(QStringLiteral("PanelNote"));
    resultLabel_->setWordWrap(true);
    root->addWidget(resultLabel_);

    auto *actionRow = new QHBoxLayout;
    applyBtn_ = new QPushButton(ct::i18n::tr("Apply Filter"), this);
    applyBtn_->setProperty("variant", QStringLiteral("primary"));
    cancelBtn_ = new QPushButton(ct::i18n::tr("Cancel"), this);
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));
    cancelBtn_->setEnabled(false);
    actionRow->addWidget(applyBtn_, 1);
    actionRow->addWidget(cancelBtn_);
    root->addLayout(actionRow);

    auto *histRow = new QHBoxLayout;
    compareBtn_ = new QPushButton(ct::i18n::tr("Compare Original"), this);
    compareBtn_->setProperty("variant", QStringLiteral("secondary"));
    compareBtn_->setCheckable(true);
    resetRawBtn_ = new QPushButton(ct::i18n::tr("Restore Original"), this);
    resetRawBtn_->setProperty("variant", QStringLiteral("secondary"));
    undoBtn_ = new QPushButton(ct::i18n::tr("Undo"), this);
    undoBtn_->setProperty("variant", QStringLiteral("secondary"));
    redoBtn_ = new QPushButton(ct::i18n::tr("Redo"), this);
    redoBtn_->setProperty("variant", QStringLiteral("secondary"));
    histRow->addWidget(compareBtn_);
    histRow->addWidget(resetRawBtn_);
    histRow->addWidget(undoBtn_);
    histRow->addWidget(redoBtn_);
    root->addLayout(histRow);

    connect(applyBtn_, &QPushButton::clicked, this, &FilterParameterDialog::runCurrentAlgorithm);
    connect(cancelBtn_, &QPushButton::clicked, this, [this]() {
        cancelLivePreview();
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->cancelRunningFilter();
        }
        syncButtons();
    });
    connect(compareBtn_, &QPushButton::toggled, this, [this](bool on) {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->setCompareRaw(on);
        }
    });
    connect(resetRawBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->resetToRawUndoable();
            syncButtons();
        }
    });
    connect(undoBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->undo();
            syncButtons();
        }
    });
    connect(redoBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->redo();
            syncButtons();
        }
    });
    connect(liveRecursiveCheck_, &QCheckBox::toggled, this, [this](bool on) {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win) return;
        const auto p = collectParameters();
        proc::TemporalRecursiveFilter::Options opts;
        opts.alpha = p.value(QStringLiteral("alpha"), 0.25).toDouble();
        opts.adaptiveMotion = p.value(QStringLiteral("adaptiveMotion"), true).toBool();
        opts.motionThresholdNorm = p.value(QStringLiteral("motionThresholdNorm"), 0.06).toDouble();
        opts.motionBoostFactor = p.value(QStringLiteral("motionBoost"), 3.0).toDouble();
        win->setLiveRecursiveFilter(on, opts);
        resultLabel_->setText(on ? ct::i18n::tr("Enabled live-stream multi-frame recursive filtering on active window")
                                 : ct::i18n::tr("Disabled live-stream recursive filtering on active window"));
    });
    connect(resetLiveBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->resetLiveRecursiveFilter();
            resultLabel_->setText(ct::i18n::tr("Reset live-stream recursive history buffer"));
        }
    });
    connect(offlineStackBtn_, &QPushButton::clicked, this,
            &FilterParameterDialog::runOfflineMultiFrameFiles);

    connect(presetCombo_, &QComboBox::currentIndexChanged, this, [this](int idx) {
        if (!currentAlgo_ || idx <= 0) {
            if (deletePresetBtn_) deletePresetBtn_->setEnabled(false);
            return;
        }
        const QString presetId = presetCombo_->currentData().toString();
        const auto list = proc::ProcessingPresetStore::instance().algorithmPresets(currentAlgo_->id());
        for (const auto &p : list) {
            if (p.id == presetId) {
                applyParameterValues(p.params);
                if (deletePresetBtn_) deletePresetBtn_->setEnabled(!p.builtIn);
                resultLabel_->setText(ct::i18n::tr("Loaded preset \"%1\"").arg(p.name));
                return;
            }
        }
    });
    connect(savePresetBtn_, &QPushButton::clicked, this, [this]() {
        if (!currentAlgo_) return;
        bool ok = false;
        const QString algoTitle = ct::i18n::trDynamic(currentAlgo_->displayName());
        const QString name = QInputDialog::getText(
            this, ct::i18n::tr("Save Parameter Preset"),
            ct::i18n::tr("Preset name (%1):").arg(algoTitle),
            QLineEdit::Normal, ct::i18n::tr("%1 Preset").arg(algoTitle), &ok);
        if (!ok || name.trimmed().isEmpty()) return;
        proc::AlgorithmPreset p;
        p.name = name.trimmed();
        p.algorithmId = currentAlgo_->id();
        p.params = collectParameters();
        QString err;
        if (proc::ProcessingPresetStore::instance().saveAlgorithmPreset(p, &err)) {
            rebuildPresetCombo();
            resultLabel_->setText(ct::i18n::tr("Saved preset \"%1\"").arg(p.name));
            if (onStatusFeedback) onStatusFeedback(resultLabel_->text(), false);
        } else {
            resultLabel_->setText(err);
            if (onStatusFeedback) onStatusFeedback(err, true);
        }
    });
    connect(deletePresetBtn_, &QPushButton::clicked, this, [this]() {
        if (!currentAlgo_ || presetCombo_->currentIndex() <= 0) return;
        const QString presetId = presetCombo_->currentData().toString();
        QString err;
        if (proc::ProcessingPresetStore::instance().deleteAlgorithmPreset(presetId, &err)) {
            rebuildPresetCombo();
            resultLabel_->setText(ct::i18n::tr("Deleted user preset"));
        } else {
            resultLabel_->setText(err);
        }
    });
    connect(resetDefaultBtn_, &QPushButton::clicked, this, [this]() {
        if (!currentAlgo_) return;
        applyParameterValues(currentAlgo_->defaultParameters());
        const QSignalBlocker block(presetCombo_);
        presetCombo_->setCurrentIndex(0);
        if (deletePresetBtn_) deletePresetBtn_->setEnabled(false);
        resultLabel_->setText(ct::i18n::tr("Restored default algorithm parameters"));
    });
}

FilterParameterDialog::~FilterParameterDialog() { cancelLivePreview(); }

void FilterParameterDialog::hideEvent(QHideEvent *event) {
    cancelLivePreview();
    QWidget::hideEvent(event);
}

void FilterParameterDialog::cancelLivePreview() {
    if (livePreviewTimer_) livePreviewTimer_->stop();
    if (previewTarget_) previewTarget_->clearFilterPreview();
    previewTarget_.clear();
    if (resultLabel_ && (resultLabel_->text().startsWith(ct::i18n::tr("Preview")) ||
                         resultLabel_->text().startsWith(ct::i18n::tr("Generating preview")))) {
        resultLabel_->setText(ct::i18n::tr("Ready"));
    }
}

void FilterParameterDialog::scheduleLivePreview() {
    if (suppressingLivePreview_) return;
    cancelLivePreview();
    if (!isVisible() || !currentAlgo_ || currentAlgo_->isTemporalMultiFrame() ||
        !livePreviewCheck_ || !livePreviewCheck_->isChecked()) return;
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->hasImage() || win->isLiveStream()) return;
    previewTarget_ = win;
    previewContentVersion_ = win->contentVersion();
    previewSourceEpoch_ = win->document()->sourceEpoch();
    livePreviewTimer_->start();
    syncButtons();
}

void FilterParameterDialog::runLivePreview() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!isVisible() || !previewTarget_ || win != previewTarget_ ||
        win->contentVersion() != previewContentVersion_ ||
        win->document()->sourceEpoch() != previewSourceEpoch_) {
        cancelLivePreview();
        syncButtons();
        return;
    }
    QPointer<FilterParameterDialog> guard(this);
    QPointer<ImageWindow> target(win);
    resultLabel_->setText(ct::i18n::tr("Generating preview..."));
    const bool started = win->requestFilterPreview(currentAlgo_->id(), collectParameters(),
        applyOnRawCheck_->isChecked(), [guard, target](const proc::FilterExecutionResult &res) {
            if (!guard || !target) return;
            auto *active = guard->activeWindowGetter_ ? guard->activeWindowGetter_() : nullptr;
            if (!guard->isVisible() || guard->previewTarget_ != target || active != target) {
                guard->cancelLivePreview();
                return;
            }
            guard->resultLabel_->setText(res.ok
                ? ct::i18n::tr("Preview: %1; click Apply to commit, or Cancel to restore").arg(res.algorithmName)
                : ct::i18n::tr("Preview failed: %1").arg(res.errorMessage));
            guard->syncButtons();
        });
    if (!started) {
        cancelLivePreview();
        resultLabel_->setText(ct::i18n::tr("Preview unavailable"));
        syncButtons();
    }
}

void FilterParameterDialog::openForAlgorithm(const QString &algorithmId) {
    auto algo = proc::ImageFilterRegistry::instance().find(algorithmId);
    if (!algo) return;
    cancelLivePreview();
    if (currentAlgo_) {
        savedParamsByAlgo_.insert(currentAlgo_->id(), collectParameters());
    }
    currentAlgo_ = std::move(algo);
    const QString algoTitle = ct::i18n::trDynamic(currentAlgo_->displayName());
    const QString panelTitle = ct::i18n::tr("Image Processing · %1").arg(algoTitle);
    setWindowTitle(panelTitle);
    if (onTitleChanged) onTitleChanged(panelTitle);
    titleLabel_->setText(algoTitle);
    descLabel_->setText(ct::i18n::trDynamic(currentAlgo_->description()));
    const QSignalBlocker rawBlock(applyOnRawCheck_);
    const QSignalBlocker previewBlock(livePreviewCheck_);
    if (applyOnRawCheck_) applyOnRawCheck_->setChecked(AppSettings::instance().defaultApplyOnRaw());
    if (livePreviewCheck_) livePreviewCheck_->setChecked(AppSettings::instance().filterLivePreview());
    if (livePreviewTimer_) livePreviewTimer_->stop();
    temporalBox_->setVisible(currentAlgo_->isTemporalMultiFrame());
    applyBtn_->setText(currentAlgo_->isTemporalMultiFrame()
                           ? ct::i18n::tr("Apply Current Parameters")
                           : ct::i18n::tr("Apply %1").arg(algoTitle));
    rebuildParameterForm();
    rebuildPresetCombo();
    syncActiveWindow();
    if (!parentWidget()) {
        adjustSize();
        show();
        raise();
        activateWindow();
    }
}

void FilterParameterDialog::rebuildPresetCombo() {
    if (!presetCombo_ || !currentAlgo_) return;
    const QSignalBlocker block(presetCombo_);
    presetCombo_->clear();
    presetCombo_->addItem(ct::i18n::tr("Custom"), QString());
    const auto list = proc::ProcessingPresetStore::instance().algorithmPresets(currentAlgo_->id());
    for (const auto &p : list) {
        const QString label = p.builtIn ? (p.name + ct::i18n::tr(" [Built-in]")) : p.name;
        presetCombo_->addItem(label, p.id);
    }
    if (deletePresetBtn_) deletePresetBtn_->setEnabled(false);
}

void FilterParameterDialog::applyParameterValues(const proc::FilterParameterMap &params) {
    if (!currentAlgo_) return;
    suppressingLivePreview_ = true;
    for (const auto &desc : currentAlgo_->parameterSchema()) {
        QWidget *w = paramWidgets_.value(desc.key, nullptr);
        if (!w) continue;
        const QVariant val = params.contains(desc.key) ? params.value(desc.key) : desc.defaultValue;
        switch (desc.kind) {
        case proc::ParameterKind::Int:
            if (auto *s = qobject_cast<QSpinBox *>(w)) s->setValue(val.toInt());
            break;
        case proc::ParameterKind::Double:
            if (auto *ds = qobject_cast<QDoubleSpinBox *>(w)) ds->setValue(val.toDouble());
            break;
        case proc::ParameterKind::Bool:
            if (auto *chk = qobject_cast<QCheckBox *>(w)) chk->setChecked(val.toBool());
            break;
        case proc::ParameterKind::Enum:
            if (auto *cb = qobject_cast<QComboBox *>(w)) {
                const int idx = cb->findData(val.toString());
                if (idx >= 0) cb->setCurrentIndex(idx);
            }
            break;
        case proc::ParameterKind::FilePath:
            if (auto *le = qobject_cast<QLineEdit *>(w)) le->setText(val.toString());
            break;
        }
    }
    suppressingLivePreview_ = false;
    scheduleLivePreview();
}

void FilterParameterDialog::rebuildParameterForm() {
    while (paramForm_->rowCount() > 0) {
        paramForm_->removeRow(0);
    }
    paramWidgets_.clear();
    if (!currentAlgo_) return;

    const auto saved = savedParamsByAlgo_.value(
        currentAlgo_->id(), AppSettings::instance().filterDefaults(currentAlgo_->id()));
    for (const auto &desc : currentAlgo_->parameterSchema()) {
        QWidget *editor = nullptr;
        const QVariant val = saved.contains(desc.key) ? saved.value(desc.key) : desc.defaultValue;
        switch (desc.kind) {
        case proc::ParameterKind::Int: {
            auto *spin = new QSpinBox(formContainer_);
            spin->setRange(static_cast<int>(desc.minValue), static_cast<int>(desc.maxValue));
            spin->setSingleStep(std::max(1, static_cast<int>(desc.step)));
            const QString unitText = ct::i18n::trDynamic(desc.unit);
            if (!unitText.isEmpty()) spin->setSuffix(QStringLiteral(" ") + unitText);
            spin->setValue(val.toInt());
            editor = spin;
            break;
        }
        case proc::ParameterKind::Double: {
            auto *dspin = new QDoubleSpinBox(formContainer_);
            dspin->setDecimals(desc.decimals);
            dspin->setRange(desc.minValue, desc.maxValue);
            dspin->setSingleStep(desc.step);
            const QString unitText = ct::i18n::trDynamic(desc.unit);
            if (!unitText.isEmpty()) dspin->setSuffix(QStringLiteral(" ") + unitText);
            dspin->setValue(val.toDouble());
            editor = dspin;
            break;
        }
        case proc::ParameterKind::Bool: {
            auto *chk = new QCheckBox(ct::i18n::tr("Enable"), formContainer_);
            chk->setChecked(val.toBool());
            editor = chk;
            break;
        }
        case proc::ParameterKind::Enum: {
            auto *combo = new QComboBox(formContainer_);
            combo->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
            for (int i = 0; i < desc.enumLabels.size(); ++i) {
                const QString ev = (i < desc.enumValues.size())
                                       ? desc.enumValues.at(i)
                                       : desc.enumLabels.at(i);
                combo->addItem(ct::i18n::trDynamic(desc.enumLabels.at(i)), ev);
            }
            const int idx = combo->findData(val.toString());
            if (idx >= 0) combo->setCurrentIndex(idx);
            editor = combo;
            break;
        }
        case proc::ParameterKind::FilePath: {
            auto *rowWidget = new QWidget(formContainer_);
            auto *h = new QHBoxLayout(rowWidget);
            h->setContentsMargins(0, 0, 0, 0);
            h->setSpacing(4);
            auto *edit = new QLineEdit(val.toString(), rowWidget);
            edit->setPlaceholderText(ct::i18n::tr("Optional: select reference image file..."));
            auto *browse = new QPushButton(ct::i18n::tr("Browse..."), rowWidget);
            browse->setProperty("variant", QStringLiteral("secondary"));
            h->addWidget(edit, 1);
            h->addWidget(browse);
            connect(browse, &QPushButton::clicked, this, [this, editGuard = QPointer<QLineEdit>(edit)]() {
                const QString path = QFileDialog::getOpenFileName(
                    this, ct::i18n::tr("Select Reference Image File"),
                    AppSettings::instance().lastImageDirectory(),
                    io::openImageDialogFilter());
                if (editGuard && !path.isEmpty()) editGuard->setText(path);
            });
            edit->setToolTip(ct::i18n::trDynamic(desc.tooltip));
            paramWidgets_.insert(desc.key, edit);
            paramForm_->addRow(ct::i18n::trDynamic(desc.label) + QStringLiteral(":"), rowWidget);
            editor = nullptr; // Already added
            break;
        }
        }
        if (editor) {
            editor->setToolTip(ct::i18n::trDynamic(desc.tooltip));
            paramWidgets_.insert(desc.key, editor);
            paramForm_->addRow(ct::i18n::trDynamic(desc.label) + QStringLiteral(":"), editor);
            auto scheduleLive = [this]() { scheduleLivePreview(); };
            if (auto *s = qobject_cast<QSpinBox *>(editor)) {
                connect(s, &QSpinBox::valueChanged, this, [scheduleLive](int) { scheduleLive(); });
            } else if (auto *ds = qobject_cast<QDoubleSpinBox *>(editor)) {
                connect(ds, &QDoubleSpinBox::valueChanged, this, [scheduleLive](double) { scheduleLive(); });
            } else if (auto *chk = qobject_cast<QCheckBox *>(editor)) {
                connect(chk, &QCheckBox::toggled, this, [scheduleLive](bool) { scheduleLive(); });
            } else if (auto *cb = qobject_cast<QComboBox *>(editor)) {
                connect(cb, &QComboBox::currentIndexChanged, this, [scheduleLive](int) { scheduleLive(); });
            }
        }
    }
}

proc::FilterParameterMap FilterParameterDialog::collectParameters() const {
    proc::FilterParameterMap map;
    if (!currentAlgo_) return map;
    for (const auto &desc : currentAlgo_->parameterSchema()) {
        QWidget *w = paramWidgets_.value(desc.key, nullptr);
        if (!w) continue;
        switch (desc.kind) {
        case proc::ParameterKind::Int:
            map.insert(desc.key, qobject_cast<QSpinBox *>(w)->value());
            break;
        case proc::ParameterKind::Double:
            map.insert(desc.key, qobject_cast<QDoubleSpinBox *>(w)->value());
            break;
        case proc::ParameterKind::Bool:
            map.insert(desc.key, qobject_cast<QCheckBox *>(w)->isChecked());
            break;
        case proc::ParameterKind::Enum:
            map.insert(desc.key, qobject_cast<QComboBox *>(w)->currentData().toString());
            break;
        case proc::ParameterKind::FilePath:
            map.insert(desc.key, qobject_cast<QLineEdit *>(w)->text().trimmed());
            break;
        }
    }
    return map;
}

void FilterParameterDialog::syncActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (previewTarget_ && (win != previewTarget_ ||
        win->contentVersion() != previewContentVersion_ ||
        win->document()->sourceEpoch() != previewSourceEpoch_)) cancelLivePreview();
    if (!win) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image"));
    } else {
        targetWindowLabel_->setText(win->displayTitle());
        if (liveRecursiveCheck_) {
            const QSignalBlocker block(liveRecursiveCheck_);
            liveRecursiveCheck_->setChecked(win->isLiveRecursiveEnabled());
        }
    }
    syncButtons();
}

void FilterParameterDialog::syncButtons() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    const bool hasImg = win && win->hasImage();
    const bool busy = win && win->isFilterRunning();
    applyBtn_->setEnabled(hasImg && !busy);
    cancelBtn_->setEnabled(busy || !previewTarget_.isNull());
    if (compareBtn_) {
        const QSignalBlocker block(compareBtn_);
        compareBtn_->setEnabled(hasImg && win->canvas()->hasProcessedImage());
        compareBtn_->setChecked(hasImg && win->isComparingRaw());
    }
    resetRawBtn_->setEnabled(hasImg && win->canvas()->hasProcessedImage() && !busy);
    undoBtn_->setEnabled(win && win->canUndo() && !busy);
    undoBtn_->setToolTip(win && win->canUndo()
                             ? ct::i18n::tr("Undo: %1").arg(win->undoText())
                             : ct::i18n::tr("Nothing to undo"));
    redoBtn_->setEnabled(win && win->canRedo() && !busy);
    redoBtn_->setToolTip(win && win->canRedo()
                             ? ct::i18n::tr("Redo: %1").arg(win->redoText())
                             : ct::i18n::tr("Nothing to redo"));
}

void FilterParameterDialog::runCurrentAlgorithm() {
    cancelLivePreview();
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!currentAlgo_ || !win || !win->hasImage()) {
        resultLabel_->setText(ct::i18n::tr("Open or select an image window first"));
        return;
    }
    const auto params = collectParameters();
    savedParamsByAlgo_.insert(currentAlgo_->id(), params);

    if (currentAlgo_->isTemporalMultiFrame()) {
        proc::TemporalRecursiveFilter::Options opts;
        opts.alpha = params.value(QStringLiteral("alpha"), 0.25).toDouble();
        opts.adaptiveMotion = params.value(QStringLiteral("adaptiveMotion"), true).toBool();
        opts.motionThresholdNorm = params.value(QStringLiteral("motionThresholdNorm"), 0.06).toDouble();
        opts.motionBoostFactor = params.value(QStringLiteral("motionBoost"), 3.0).toDouble();
        win->setLiveRecursiveFilter(liveRecursiveCheck_->isChecked(), opts);
        resultLabel_->setText(ct::i18n::tr("Recursive filter parameters updated; enable live-stream mode or select multi-frame files"));
        return;
    }

    resultLabel_->setText(ct::i18n::tr("Executing %1...").arg(ct::i18n::trDynamic(currentAlgo_->displayName())));
    QPointer<FilterParameterDialog> guard(this);
    (void)win->applyFilterAsync(
        currentAlgo_->id(), params, applyOnRawCheck_->isChecked(),
        {},
        [guard](const proc::FilterExecutionResult &res) {
            if (!guard) return;
            if (res.canceled) {
                guard->resultLabel_->setText(ct::i18n::tr("Aborted %1").arg(ct::i18n::trDynamic(res.algorithmName)));
            } else if (!res.ok) {
                guard->resultLabel_->setText(ct::i18n::tr("Failed: %1").arg(res.errorMessage));
                if (guard->onStatusFeedback) guard->onStatusFeedback(res.errorMessage, true);
            } else {
                guard->resultLabel_->setText(res.summary);
                if (guard->onStatusFeedback) guard->onStatusFeedback(res.summary, false);
            }
            guard->syncButtons();
        });
    syncButtons();
}

void FilterParameterDialog::runOfflineMultiFrameFiles() {
    QPointer<ImageWindow> winGuard(activeWindowGetter_ ? activeWindowGetter_() : nullptr);
    if (!winGuard) {
        resultLabel_->setText(ct::i18n::tr("Please open or create an image window first"));
        return;
    }
    QPointer<FilterParameterDialog> selfGuard(this);
    const QStringList paths = QFileDialog::getOpenFileNames(
        this, ct::i18n::tr("Select Multi-Frame Image Sequence (for Recursive Filtering)"),
        AppSettings::instance().lastImageDirectory(),
        io::openImageDialogFilter());
    if (!selfGuard || !winGuard) return;
    if (paths.size() < 2) {
        resultLabel_->setText(ct::i18n::tr("Please select at least 2 images for a multi-frame sequence"));
        return;
    }
    std::vector<cv::Mat> frames;
    frames.reserve(static_cast<std::size_t>(paths.size()));
    for (const auto &p : paths) {
        io::LoadedCtImage loaded;
        if (!io::loadCtImageFile(p, &loaded) || loaded.image.isNull()) continue;
        cv::Mat m = proc::qImageToCvMatCopy(loaded.image);
        if (!frames.empty() &&
            (m.size() != frames.front().size() || m.depth() != frames.front().depth())) {
            continue;
        }
        frames.push_back(std::move(m));
    }
    if (frames.size() < 2) {
        resultLabel_->setText(ct::i18n::tr("Fewer than 2 valid same-size images available"));
        return;
    }
    const auto params = collectParameters();
    proc::TemporalRecursiveFilter::Options opts;
    opts.alpha = params.value(QStringLiteral("alpha"), 0.25).toDouble();
    opts.adaptiveMotion = params.value(QStringLiteral("adaptiveMotion"), true).toBool();
    opts.motionThresholdNorm = params.value(QStringLiteral("motionThresholdNorm"), 0.06).toDouble();
    opts.motionBoostFactor = params.value(QStringLiteral("motionBoost"), 3.0).toDouble();

    resultLabel_->setText(ct::i18n::tr("Running multi-frame recursive filter on %1 frames...").arg(frames.size()));
    QPointer<FilterParameterDialog> guard(this);
    (void)winGuard->applyMultiFrameRecursiveStackAsync(
        std::move(frames), opts,
        {},
        [guard](const proc::FilterExecutionResult &res) {
            if (!guard) return;
            guard->resultLabel_->setText(res.ok ? res.summary : res.errorMessage);
            if (guard->onStatusFeedback) {
                guard->onStatusFeedback(res.ok ? res.summary : res.errorMessage, !res.ok);
            }
            guard->syncButtons();
        });
    syncButtons();
}

// ============================================================================
// MetrologySettingsDialog (Floating Auto-Edge & Physical Calibration Window)
// ============================================================================

MetrologySettingsDialog::MetrologySettingsDialog(
    std::function<ImageWindow *()> activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("MetrologySettingsDialog"));
    setWindowTitle(ct::i18n::tr("Edge Calibration"));
    setMinimumWidth(300);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    targetWindowLabel_ = new QLabel(ct::i18n::tr("Active Image"), this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelBadge"));
    root->addWidget(targetWindowLabel_);

    auto *edgeCard = new QFrame(this);
    edgeCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *ef = new QFormLayout(edgeCard);
    ui::bindStandardLayout(ef);

    autoEdgeCheck_ = new QCheckBox(ct::i18n::tr("Automatically detect dual specimen edges on line measurements"), edgeCard);
    autoEdgeCheck_->setChecked(true);
    ef->addRow(autoEdgeCheck_);

    modeCombo_ = new QComboBox(edgeCard);
    modeCombo_->addItem(ct::i18n::tr("1D Gaussian Derivative Sub-Pixel Caliper (Recommended)"),
                        static_cast<int>(proc::EdgeDetectorMode::Caliper1D));
    modeCombo_->addItem(ct::i18n::tr("Steger Sub-Pixel Contour (EdgesSubPix)"),
                        static_cast<int>(proc::EdgeDetectorMode::StegerEdgesSubPix));
    ef->addRow(ct::i18n::tr("Edge Algorithm:"), modeCombo_);

    bandWidthSpin_ = new QSpinBox(edgeCard);
    bandWidthSpin_->setRange(1, 21);
    bandWidthSpin_->setSingleStep(2);
    bandWidthSpin_->setSuffix(QStringLiteral(" px"));
    bandWidthSpin_->setValue(5);
    ef->addRow(ct::i18n::tr("Caliper Bandwidth:"), bandWidthSpin_);

    smoothSigmaSpin_ = new QDoubleSpinBox(edgeCard);
    smoothSigmaSpin_->setRange(0.5, 5.0);
    smoothSigmaSpin_->setSingleStep(0.2);
    smoothSigmaSpin_->setDecimals(2);
    smoothSigmaSpin_->setValue(1.5);
    ef->addRow(ct::i18n::tr("Gaussian Sigma:"), smoothSigmaSpin_);

    polarityCombo_ = new QComboBox(edgeCard);
    polarityCombo_->addItem(ct::i18n::tr("Any Edge"), static_cast<int>(proc::EdgePolarity::Any));
    polarityCombo_->addItem(ct::i18n::tr("Dark -> Bright Only"), static_cast<int>(proc::EdgePolarity::DarkToBright));
    polarityCombo_->addItem(ct::i18n::tr("Bright -> Dark Only"), static_cast<int>(proc::EdgePolarity::BrightToDark));
    ef->addRow(ct::i18n::tr("Edge Polarity:"), polarityCombo_);

    threshSpin_ = new QDoubleSpinBox(edgeCard);
    threshSpin_->setRange(0.05, 0.85);
    threshSpin_->setSingleStep(0.05);
    threshSpin_->setDecimals(2);
    threshSpin_->setValue(0.25);
    ef->addRow(ct::i18n::tr("Gradient Threshold:"), threshSpin_);
    root->addWidget(edgeCard);

    auto *calCard = new QFrame(this);
    calCard->setObjectName(QStringLiteral("SettingsCard"));
    auto *cf = new QFormLayout(calCard);
    ui::bindStandardLayout(cf);

    pixelSpacingSpin_ = new QDoubleSpinBox(calCard);
    pixelSpacingSpin_->setRange(0.0, 10.0);
    pixelSpacingSpin_->setDecimals(5);
    pixelSpacingSpin_->setSingleStep(0.01);
    pixelSpacingSpin_->setSuffix(QStringLiteral(" mm/px"));
    pixelSpacingSpin_->setToolTip(ct::i18n::tr("Set to 0 to display pixel units only (px / px²)"));
    cf->addRow(ct::i18n::tr("Physical Pixel Spacing:"), pixelSpacingSpin_);

    auto *refRow = new QHBoxLayout;
    knownLengthMmSpin_ = new QDoubleSpinBox(calCard);
    knownLengthMmSpin_->setRange(0.01, 5000.0);
    knownLengthMmSpin_->setDecimals(3);
    knownLengthMmSpin_->setValue(10.0);
    knownLengthMmSpin_->setSuffix(QStringLiteral(" mm"));
    calibrateLineBtn_ = new QPushButton(ct::i18n::tr("Calibrate from Selected Line"), calCard);
    calibrateLineBtn_->setProperty("variant", QStringLiteral("secondary"));
    refRow->addWidget(knownLengthMmSpin_, 1);
    refRow->addWidget(calibrateLineBtn_);
    cf->addRow(ct::i18n::tr("Known Reference:"), refRow);
    root->addWidget(calCard);

    auto *applyBtn = new QPushButton(ct::i18n::tr("Apply Settings (Undoable)"), this);
    applyBtn->setProperty("variant", QStringLiteral("primary"));
    root->addWidget(applyBtn);

    connect(applyBtn, &QPushButton::clicked, this,
            &MetrologySettingsDialog::applyOptionsToActiveWindow);
    connect(calibrateLineBtn_, &QPushButton::clicked, this,
            &MetrologySettingsDialog::calibrateFromSelectedLine);
}

void MetrologySettingsDialog::syncFromActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas()) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image window"));
        return;
    }
    targetWindowLabel_->setText(ct::i18n::tr("Target window: %1").arg(win->displayTitle()));
    const auto opts = win->canvas()->edgeDetectOptions();
    autoEdgeCheck_->setChecked(opts.enabled);
    modeCombo_->setCurrentIndex(modeCombo_->findData(static_cast<int>(opts.mode)));
    bandWidthSpin_->setValue(opts.bandWidthPx);
    smoothSigmaSpin_->setValue(opts.smoothSigma);
    polarityCombo_->setCurrentIndex(polarityCombo_->findData(static_cast<int>(opts.polarity)));
    threshSpin_->setValue(opts.gradientThresholdRatio);
    pixelSpacingSpin_->setValue(win->canvas()->pixelSpacingMm());
}

void MetrologySettingsDialog::applyOptionsToActiveWindow() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    proc::EdgeDetectOptions opts;
    opts.enabled = autoEdgeCheck_->isChecked();
    opts.mode = static_cast<proc::EdgeDetectorMode>(modeCombo_->currentData().toInt());
    opts.bandWidthPx = bandWidthSpin_->value();
    opts.smoothSigma = smoothSigmaSpin_->value();
    opts.polarity = static_cast<proc::EdgePolarity>(polarityCombo_->currentData().toInt());
    opts.gradientThresholdRatio = threshSpin_->value();
    const double spacing = pixelSpacingSpin_->value();

    // Persist calibrated physical pixel spacing & edge options globally
    auto &s = AppSettings::instance();
    s.setDefaultPixelSpacingMm(spacing);
    s.setEdgeDetectEnabled(opts.enabled);
    s.setEdgeDetectMode(static_cast<int>(opts.mode));
    s.setEdgeDetectBandWidth(opts.bandWidthPx);
    s.setEdgeDetectSmoothSigma(opts.smoothSigma);
    s.setEdgeDetectPolarity(static_cast<int>(opts.polarity));
    s.setEdgeDetectThresholdRatio(opts.gradientThresholdRatio);
    s.save();

    if (win && win->canvas()) {
        win->setEdgeDetectOptionsUndoable(opts);
        win->setPixelSpacingUndoable(spacing);
    }
    if (onStatusFeedback) {
        onStatusFeedback(ct::i18n::tr("Applied and persisted edge detection & pixel spacing (%1 mm/px)")
                             .arg(spacing, 0, 'f', 5),
                         false);
    }
}

void MetrologySettingsDialog::calibrateFromSelectedLine() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas()) return;
    const auto selId = win->canvas()->selectedMeasurementId();
    for (const auto &m : win->canvas()->measurements()) {
        if (m.kind == proc::MeasurementKind::Line &&
            (selId == 0 || m.id == selId)) {
            const double px = m.edgeDetected ? m.edgeDistancePx : m.fullLengthPx;
            if (px > 1e-6) {
                const double spacing = knownLengthMmSpin_->value() / px;
                pixelSpacingSpin_->setValue(spacing);
                win->setPixelSpacingUndoable(spacing);
                AppSettings::instance().setDefaultPixelSpacingMm(spacing);
                AppSettings::instance().save();
                if (onStatusFeedback) {
                    onStatusFeedback(ct::i18n::tr("Calibrated from Line #%1 and persisted: %2 mm/px")
                                         .arg(m.id)
                                         .arg(spacing, 0, 'f', 5),
                                     false);
                }
                return;
            }
        }
    }
    if (onStatusFeedback) {
        onStatusFeedback(ct::i18n::tr("Please draw and select a line measurement on the current image first"), true);
    }
}

// ============================================================================
// MeasurementListDialog (Floating Per-Window Measurement Summary & CSV Export)
// ============================================================================

MeasurementListDialog::MeasurementListDialog(
    std::function<ImageWindow *()> activeWindowGetter, QWidget *parent)
    : QWidget(parent),
      activeWindowGetter_(std::move(activeWindowGetter)) {
    setObjectName(QStringLiteral("MeasurementListDialog"));
    setWindowTitle(ct::i18n::tr("Measurement List"));
    setMinimumWidth(320);

    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);

    targetWindowLabel_ = new QLabel(this);
    targetWindowLabel_->setObjectName(QStringLiteral("PanelNote"));
    root->addWidget(targetWindowLabel_);

    table_ = new QTableWidget(0, 4, this);
    table_->setHorizontalHeaderLabels(
        {QStringLiteral("ID"), ct::i18n::tr("Kind"),
         ct::i18n::tr("Primary Value"), ct::i18n::tr("Geometry & ROI Intensity Statistics")});
    table_->verticalHeader()->setVisible(false);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    table_->setSelectionMode(QAbstractItemView::SingleSelection);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->setColumnWidth(0, 46);
    table_->setColumnWidth(1, 70);
    table_->setColumnWidth(2, 180);
    root->addWidget(table_, 1);

    auto *row = new QHBoxLayout;
    cnrRefBtn_ = new QPushButton(ct::i18n::tr("Set as CNR Reference Background"), this);
    cnrRefBtn_->setProperty("variant", QStringLiteral("secondary"));
    cnrRefBtn_->setToolTip(ct::i18n::tr("Designate an area ROI as reference background to compute CNR for all other ROIs"));
    deleteBtn_ = new QPushButton(ct::i18n::tr("Delete Selected"), this);
    deleteBtn_->setProperty("variant", QStringLiteral("secondary"));
    clearBtn_ = new QPushButton(ct::i18n::tr("Clear All"), this);
    clearBtn_->setProperty("variant", QStringLiteral("secondary"));
    exportBtn_ = new QPushButton(ct::i18n::tr("Export CSV..."), this);
    exportBtn_->setProperty("variant", QStringLiteral("primary"));
    row->addWidget(cnrRefBtn_);
    row->addWidget(deleteBtn_);
    row->addWidget(clearBtn_);
    row->addStretch(1);
    row->addWidget(exportBtn_);
    root->addLayout(row);

    connect(cnrRefBtn_, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas()) return;
        const int r = table_->currentRow();
        if (r < 0 || !table_->item(r, 0)) return;
        const auto id = table_->item(r, 0)->text().toULongLong();
        const auto nextId = (win->canvas()->cnrReferenceMeasurementId() == id) ? 0ULL : id;
        win->canvas()->setCnrReferenceMeasurementId(nextId);
        refreshTable();
        if (onStatusFeedback) {
            onStatusFeedback(nextId != 0 ? ct::i18n::tr("Set ROI #%1 as CNR reference background").arg(nextId)
                                         : ct::i18n::tr("Cleared CNR reference background"),
                             false);
        }
    });

    connect(table_, &QTableWidget::itemSelectionChanged, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        if (!win || !win->canvas()) return;
        const int r = table_->currentRow();
        if (r >= 0 && table_->item(r, 0)) {
            win->canvas()->setSelectedMeasurementId(
                table_->item(r, 0)->text().toULongLong());
        }
    });
    connect(deleteBtn_, &QPushButton::clicked, this, [this]() {
        auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
        const int r = table_->currentRow();
        if (!win || r < 0 || !table_->item(r, 0)) return;
        win->deleteMeasurementUndoable(table_->item(r, 0)->text().toULongLong());
        refreshTable();
    });
    connect(clearBtn_, &QPushButton::clicked, this, [this]() {
        if (auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr) {
            win->clearMeasurementsUndoable();
            refreshTable();
        }
    });
    connect(exportBtn_, &QPushButton::clicked, this, [this]() {
        QPointer<ImageWindow> winGuard(activeWindowGetter_ ? activeWindowGetter_() : nullptr);
        if (!winGuard || !winGuard->canvas() || winGuard->canvas()->measurements().empty()) return;
        QPointer<MeasurementListDialog> selfGuard(this);
        const QString path = QFileDialog::getSaveFileName(
            this, ct::i18n::tr("Export Measurements CSV"),
            QStringLiteral("measurements.csv"),
            QStringLiteral("CSV (*.csv)"));
        if (!selfGuard || !winGuard || !winGuard->canvas() || path.isEmpty()) return;
        QSaveFile f(path);
        if (f.open(QIODevice::WriteOnly | QIODevice::Text)) {
            f.write("\xEF\xBB\xBF"); // UTF-8 BOM for Excel Chinese display
            f.write(proc::exportMeasurementsCsv(winGuard->canvas()->measurements(),
                                                winGuard->canvas()->pixelSpacingMm()).toUtf8());
            if (f.commit() && onStatusFeedback) {
                onStatusFeedback(ct::i18n::tr("Exported measurements to %1").arg(path), false);
            }
        }
    });
}

void MeasurementListDialog::refreshTable() {
    auto *win = activeWindowGetter_ ? activeWindowGetter_() : nullptr;
    if (!win || !win->canvas()) {
        targetWindowLabel_->setText(ct::i18n::tr("No active image window currently"));
        table_->setRowCount(0);
        return;
    }
    const auto &items = win->canvas()->measurements();
    const double mm = win->canvas()->pixelSpacingMm();
    targetWindowLabel_->setText(
        ct::i18n::tr("Window: %1 · %2 measurements · Calibration: %3")
            .arg(win->displayTitle())
            .arg(items.size())
            .arg(mm > 1e-9 ? QStringLiteral("%1 mm/px").arg(mm, 0, 'f', 5)
                           : ct::i18n::tr("Pixel mode (px)")));
    const QSignalBlocker block(table_);
    const auto cnrRefId = win->canvas()->cnrReferenceMeasurementId();
    table_->setRowCount(static_cast<int>(items.size()));
    for (int i = 0; i < static_cast<int>(items.size()); ++i) {
        const auto &m = items[static_cast<std::size_t>(i)];
        QString kindStr = proc::measurementKindName(m.kind);
        if (m.id == cnrRefId) kindStr += ct::i18n::tr(" [CNR Ref]");
        table_->setItem(i, 0, new QTableWidgetItem(QString::number(m.id)));
        table_->setItem(i, 1, new QTableWidgetItem(kindStr));
        table_->setItem(i, 2, new QTableWidgetItem(m.primaryDisplayText(mm)));
        table_->setItem(i, 3, new QTableWidgetItem(m.secondaryDisplayText(mm)));
    }
}

} // namespace ct
