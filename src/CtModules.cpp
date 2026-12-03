#include "CtModules.h"

#include "AppSettings.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/theme/IconManager.h"
#include "ui/dialogs/AdvancedImageDialogs.h"
#include "ui/dialogs/DisplayAnalysisDialogs.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/windows/ImageWindow.h"
#include "ui/components/LogPanel.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/components/SafetyStatusBanner.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/components/StatusPanels.h"
#include "TestImages.h"
#include "ui/theme/ThemeManager.h"
#include "acquisition/AcquisitionRuntime.h"
#include "io/CtImageCodec.h"
#include "processing/ImageFilterFramework.h"
#include "processing/MetrologyFramework.h"

#include <workbench/CommandRegistry.h>
#include <workbench/Services.h>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QSet>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>

namespace ct {
namespace {
using workbench::CommandPlacement;
using workbench::CommandSize;
using workbench::DockLocation;
using workbench::PanelPlacement;

QAction *action(QWidget *owner, const QString &text, const QString &icon,
                const QKeySequence &shortcut = {}) {
    auto *created = new QAction(text, owner);
    created->setShortcut(shortcut);
    created->setToolTip(text);
    IconManager::instance().bind(created, icon, 20);
    return created;
}

void report(workbench::WorkbenchShell &shell, const QString &message,
            bool error = false) {
    shell.showStatusMessage(message, error, error ? 10000 : 5000);
    if (error) NotificationManager::instance().notify(QStringLiteral("CTStudio"), message);
}

QString friendlyPairShort(acq::PairId pair) {
    switch (pair) {
    case acq::PairId::P300_AREA: return QStringLiteral("300kV 面阵");
    case acq::PairId::P300_LINE: return QStringLiteral("300kV 线阵");
    case acq::PairId::P600_AREA: return QStringLiteral("600kV 面阵");
    case acq::PairId::P600_LINE: return QStringLiteral("600kV 线阵");
    }
    return QStringLiteral("未知组合");
}

QString friendlySysStateShort(acq::SystemState st, QString *outVisualState) {
    switch (st) {
    case acq::SystemState::Idle:
        if (outVisualState) *outVisualState = QStringLiteral("ready");
        return QStringLiteral("待机");
    case acq::SystemState::Preparing:
    case acq::SystemState::Acquiring:
        if (outVisualState) *outVisualState = QStringLiteral("busy");
        return QStringLiteral("采集中");
    case acq::SystemState::Switching:
        if (outVisualState) *outVisualState = QStringLiteral("busy");
        return QStringLiteral("切换中");
    case acq::SystemState::Stopping:
        if (outVisualState) *outVisualState = QStringLiteral("warn");
        return QStringLiteral("停止中");
    case acq::SystemState::Maintenance:
        if (outVisualState) *outVisualState = QStringLiteral("warn");
        return QStringLiteral("维护中");
    case acq::SystemState::FaultLocked:
        if (outVisualState) *outVisualState = QStringLiteral("fault");
        return QStringLiteral("故障锁定");
    default:
        if (outVisualState) *outVisualState = QStringLiteral("idle");
        return QStringLiteral("未配置");
    }
}

class LazyPanelHost final : public QWidget {
public:
    explicit LazyPanelHost(std::function<void()> ensureFn, QWidget *parent = nullptr)
        : QWidget(parent), ensureFn_(std::move(ensureFn)) {
        auto *lay = new QVBoxLayout(this);
        lay->setContentsMargins(0, 0, 0, 0);
        lay->setSpacing(0);
    }
    void setHostedWidget(QWidget *w) {
        if (!w || hosted_) return;
        hosted_ = w;
        layout()->addWidget(w);
    }
    void ensureInitialized() {
        if (!hosted_ && ensureFn_) {
            ensureFn_();
        }
    }
protected:
    void showEvent(QShowEvent *ev) override {
        ensureInitialized();
        QWidget::showEvent(ev);
    }
private:
    std::function<void()> ensureFn_;
    QWidget *hosted_ = nullptr;
};

void updateHardwareStatusPills(workbench::WorkbenchShell &shell,
                               acq::AcquisitionRuntime &rt) {
    const auto pair = rt.devices().activePair();
    const auto sys = rt.devices().systemState();
    const auto gate = rt.devices().evaluateRuntimeSafetyGate();
    const auto srcSnap = rt.devices().activeSource()
                             ? rt.devices().activeSource()->snapshot()
                             : acq::SourceSnapshot{};

    QString sysVisual;
    const QString sysText = friendlySysStateShort(sys, &sysVisual);
    shell.setStatusFieldRich(
        QStringLiteral("workflow"), sysText,
        QStringLiteral("系统状态：%1").arg(sysText), sysVisual);

    const QString pairText = friendlyPairShort(pair);
    shell.setStatusFieldRich(
        QStringLiteral("pair"), pairText,
        QStringLiteral("当前光路组合：%1 (%2)")
            .arg(pairText, QString::fromLatin1(acq::toString(pair))));

    const bool safeOk = gate.ok();
    shell.setStatusFieldRich(
        QStringLiteral("interlock"),
        safeOk ? QStringLiteral("联锁正常") : QStringLiteral("联锁阻断"),
        safeOk ? QStringLiteral("安全联锁已通过（门禁闭锁 · 急停释放 · 冷却正常）")
               : QString::fromStdString(gate.message),
        safeOk ? QStringLiteral("ready") : QStringLiteral("fault"));

    const bool sim = srcSnap.identity.simulated;
    shell.setStatusFieldRich(
        QStringLiteral("runmode"),
        sim ? QStringLiteral("模拟") : QStringLiteral("实机"),
        sim ? QStringLiteral("当前运行在本地模拟设备模式") : QStringLiteral("已连接真实硬件设备"),
        sim ? QStringLiteral("warn") : QStringLiteral("ready"));
    // Keep hidden compatibility status field synced for automated diagnostics
    shell.setStatusField(
        QStringLiteral("product"),
        QStringLiteral("%1 · %2 · %3 · [%4]")
            .arg(pairText, sysText,
                 safeOk ? QStringLiteral("联锁正常") : QStringLiteral("联锁阻断"),
                 sim ? QStringLiteral("SIM") : QStringLiteral("REAL")));
}
} // namespace

ImageModule::ImageModule(workbench::WorkbenchShell &shell) : shell_(shell) {}

ImageModule::~ImageModule() {
    if (alive_) *alive_ = false;
    auto safeDelete = [](auto &ptr) {
        if (ptr && !ptr->parent()) delete ptr;
    };
    safeDelete(filterDialog_);
    safeDelete(metrologyDialog_);
    safeDelete(measureListDialog_);
    safeDelete(windowLevelDialog_);
    safeDelete(lineProfileDialog_);
    safeDelete(calibrationDialog_);
    safeDelete(fftDialog_);
    safeDelete(presetRecipeDialog_);
    safeDelete(multiImageDialog_);
}

QString ImageModule::moduleId() const { return QStringLiteral("ct.image"); }

QString ImageModule::nextId() {
    QString id;
    do { id = QStringLiteral("image.%1").arg(++nextSequence_); }
    while (shell_.documentIds().contains(id));
    return id;
}

ImageWindow *ImageModule::activeImage() const {
    return dynamic_cast<ImageWindow *>(
        shell_.documentWidget(shell_.activeDocumentId()));
}

QString ImageModule::newImage() {
    const QString id = nextId();
    const QString title = QStringLiteral("新图像 %1").arg(nextSequence_);
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id}})) {
        report(shell_, QStringLiteral("无法创建图像窗口"), true);
        return {};
    }
    return id;
}

bool ImageModule::openFile(const QString &path) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        report(shell_, QStringLiteral("图像文件不存在或不是有效文件：%1").arg(path), true);
        return false;
    }
    if (io::isRawBinaryPath(path)) {
        return openRawFile(path);
    }
    const auto id = nextId();
    const auto title = fi.completeBaseName();
    const QJsonObject source{{QStringLiteral("kind"), QStringLiteral("file")},
                             {QStringLiteral("path"), path},
                             {QStringLiteral("title"), title}};
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id},
                              {QStringLiteral("source"), source},
                              {QStringLiteral("requireImage"), true}})) {
        // Fallback for customer custom-format binary files with unrecognized extensions
        if (!io::isSupportedImagePath(path)) {
            return openRawFile(path);
        }
        report(shell_, QStringLiteral("无法打开图像：%1").arg(path), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(fi.absolutePath());
    AppSettings::instance().save();
    report(shell_, QStringLiteral("已打开 %1").arg(title));
    return true;
}

bool ImageModule::openRawFile(const QString &path) {
    const QFileInfo fi(path);
    if (!fi.exists() || !fi.isFile()) {
        report(shell_, QStringLiteral("RAW 文件不存在或不是有效文件：%1").arg(path), true);
        return false;
    }
    RawImportDialog dlg(path, shell_.window());
    if (dlg.exec() != QDialog::Accepted) return false;
    const auto id = nextId();
    const auto title = QFileInfo(path).completeBaseName();
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id}})) {
        report(shell_, QStringLiteral("无法创建图像窗口"), true);
        return false;
    }
    auto *img = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
    if (!img) return false;
    QString err;
    if (!img->openRawFile(path, dlg.options(), title, &err)) {
        shell_.closeDocument(id);
        report(shell_, QStringLiteral("导入 RAW 失败：%1").arg(err), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
    AppSettings::instance().save();
    report(shell_, QStringLiteral("已导入 RAW 图像 %1").arg(title));
    return true;
}

bool ImageModule::openSample(int index, QString *createdId) {
    const auto id = nextId();
    const auto title = demo::sampleTitle(index);
    const QJsonObject source{{QStringLiteral("kind"), QStringLiteral("sample")},
                             {QStringLiteral("index"), index},
                             {QStringLiteral("title"), title}};
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id},
                              {QStringLiteral("source"), source},
                              {QStringLiteral("requireImage"), true}})) {
        report(shell_, QStringLiteral("示例图像读取失败：%1").arg(title), true);
        return false;
    }
    if (createdId) *createdId = id;
    return true;
}

void ImageModule::openDemoImages() {
    QStringList ids;
    for (int index = 0; index < demo::kSampleCount; ++index) {
        QString id;
        if (openSample(index, &id) && !id.isEmpty()) ids.append(id);
    }
    if (ids.size() >= 2)
        shell_.splitDocumentRelative(ids.at(1), ids.at(0), Qt::Horizontal);
    if (ids.size() >= 3)
        shell_.splitDocumentRelative(ids.at(2), ids.at(0), Qt::Vertical);
    if (ids.size() >= 4)
        shell_.splitDocumentRelative(ids.at(3), ids.at(1), Qt::Vertical);
    QTimer::singleShot(0, shell_.window(), [this, ids]() {
        for (const auto &id : ids)
            if (auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id)))
                image->canvas()->fitToWindow();
    });
    if (!ids.isEmpty()) shell_.activateDocument(ids.first());
}

QAction *ImageModule::registerAction(workbench::WorkbenchContext &context,
        const QString &id, const QString &text, const QString &icon,
        const QKeySequence &shortcut, const CommandPlacement &placement,
        const std::function<void()> &callback, bool titleAction) {
    auto *created = action(shell_.window(), text, icon, shortcut);
    QObject::connect(created, &QAction::triggered, shell_.window(), callback);
    const bool ok = context.addCommand(id, created, placement);
    if (titleAction) context.addTitleAction(created);
    registered_ &= ok;
    return created;
}

FilterParameterDialog *ImageModule::filterDialog() const { return filterDialog_; }
MetrologySettingsDialog *ImageModule::metrologyDialog() const { return metrologyDialog_; }
MeasurementListDialog *ImageModule::measureListDialog() const { return measureListDialog_; }
WindowLevelHistogramDialog *ImageModule::windowLevelDialog() const { return windowLevelDialog_; }
LineProfileDialog *ImageModule::lineProfileDialog() const { return lineProfileDialog_; }
CalibrationDialog *ImageModule::calibrationDialog() const { return calibrationDialog_; }
FftFilterDialog *ImageModule::fftDialog() const { return fftDialog_; }
PresetRecipeDialog *ImageModule::presetRecipeDialog() const { return presetRecipeDialog_; }
MultiImageStudioDialog *ImageModule::multiImageDialog() const { return multiImageDialog_; }
FileExplorerPanel *ImageModule::fileExplorer() const { return fileExplorer_; }

QString ImageModule::openInMemoryResultImage(const QImage &image, const QString &title,
                                             const QString &meta) {
    if (image.isNull()) return {};
    const QString id = nextId();
    const QString caption = title.isEmpty() ? QStringLiteral("处理结果 %1").arg(nextSequence_) : title;
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, caption,
                             {{QStringLiteral("id"), id}})) {
        report(shell_, QStringLiteral("无法创建结果图像窗口"), true);
        return {};
    }
    if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(id))) {
        win->openInMemoryImage(image, caption, meta);
        shell_.setDocumentTitle(id, win->displayTitle());
        shell_.activateDocument(id);
    }
    syncActiveImageUi();
    return id;
}

ImageWindow *ImageModule::createFrozenSnapshotFromLive(ImageWindow *liveWindow) {
    if (!liveWindow || !liveWindow->document() || !liveWindow->hasImage()) {
        return nullptr;
    }
    const QString snapTitle =
        QStringLiteral("%1 · 快照 #%2").arg(liveWindow->rawTitle()).arg(++nextSnapshotSequence_);
    const auto snapOpt = liveWindow->document()->extractFreezeSnapshot(snapTitle);
    if (!snapOpt.has_value()) return nullptr;

    const ImageCanvas::ViewState vs =
        liveWindow->canvas() ? liveWindow->canvas()->viewState() : ImageCanvas::ViewState{};
    const QString id = nextId();
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, snapTitle,
                             {{QStringLiteral("id"), id}})) {
        report(shell_, QStringLiteral("无法创建实时快照窗口"), true);
        return nullptr;
    }
    auto *snapWin = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
    if (!snapWin) return nullptr;
    snapWin->openFrozenSnapshot(*snapOpt, vs);
    shell_.setDocumentTitle(id, snapWin->displayTitle());
    shell_.activateDocument(id);
    report(shell_, QStringLiteral("已从实时预览冻结快照「%1」，原实时流继续运行").arg(snapTitle));
    syncActiveImageUi();
    return snapWin;
}

void ImageModule::ensureToolPanelsRegistered(workbench::WorkbenchContext &context) {
    auto alive = alive_;
    auto getActive = [this, alive]() -> ImageWindow * {
        return *alive ? activeImage() : nullptr;
    };
    auto statusCb = [this, alive](const QString &msg, bool err) {
        if (*alive) report(shell_, msg, err);
    };
    auto bindProgress = [this, alive](auto *panel) {
        panel->onTaskBegin = [this, alive](const QString &title, int pct, std::function<void()> onCancel) -> quint64 {
            return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
        };
        panel->onTaskUpdate = [this, alive](quint64 tid, int pct, const QString &detail) {
            if (*alive) shell_.updateTask(tid, pct, detail);
        };
        panel->onTaskFinish = [this, alive](quint64 tid) {
            if (*alive) shell_.finishTask(tid);
        };
    };
    auto openWindowsGetter = [this, alive]() {
        std::vector<OpenWindowEntry> list;
        if (!*alive) return list;
        for (const auto &docId : shell_.documentIds()) {
            if (auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
                list.push_back({docId, w->displayTitle(), w});
            }
        }
        return list;
    };
    auto createResCb = [this, alive](const QImage &img, const QString &title, const QString &meta) {
        if (*alive) openInMemoryResultImage(img, title, meta);
    };

    auto registerLazyTool = [&](const QString &panelId, const QString &title,
                                const PanelPlacement &placement,
                                std::function<QWidget *(QWidget *parent)> factory) {
        auto hostPtr = std::make_shared<QPointer<LazyPanelHost>>();
        auto ensureFn = [hostPtr, factory = std::move(factory), alive]() {
            if (!*alive || !hostPtr || !*hostPtr) return;
            LazyPanelHost *h = hostPtr->data();
            if (h->layout() && h->layout()->count() > 0) return;
            if (QWidget *w = factory(h)) {
                h->setHostedWidget(w);
            }
        };
        auto *host = new LazyPanelHost(ensureFn);
        *hostPtr = host;
        toolInitializers_.insert(panelId, ensureFn);
        registered_ &= context.addPanel(panelId, title, host, placement);
    };

    registerLazyTool(QStringLiteral("tool.filter"), QStringLiteral("图像处理参数"),
        {DockLocation::Right, {}, 460, 540, true, false},
        [this, getActive, statusCb, bindProgress, alive](QWidget *parent) -> QWidget * {
            if (!filterDialog_) {
                filterDialog_ = new FilterParameterDialog(getActive, parent);
                filterDialog_->onStatusFeedback = statusCb;
                filterDialog_->onTitleChanged = [this, alive](const QString &t) {
                    if (*alive) shell_.setPanelTitle(QStringLiteral("tool.filter"), t);
                };
                bindProgress(filterDialog_.data());
            }
            return filterDialog_;
        });

    registerLazyTool(QStringLiteral("tool.metrology"), QStringLiteral("寻边标定"),
        {DockLocation::Right, {}, 390, 440, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!metrologyDialog_) {
                metrologyDialog_ = new MetrologySettingsDialog(getActive, parent);
                metrologyDialog_->onStatusFeedback = statusCb;
            }
            return metrologyDialog_;
        });

    registerLazyTool(QStringLiteral("tool.measure_list"), QStringLiteral("测量列表"),
        {DockLocation::Bottom, {}, 640, 340, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!measureListDialog_) {
                measureListDialog_ = new MeasurementListDialog(getActive, parent);
                measureListDialog_->onStatusFeedback = statusCb;
            }
            return measureListDialog_;
        });

    registerLazyTool(QStringLiteral("tool.wl_hist"), QStringLiteral("窗宽映射"),
        {DockLocation::Right, {}, 520, 460, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!windowLevelDialog_) {
                windowLevelDialog_ = new WindowLevelHistogramDialog(getActive, parent);
                windowLevelDialog_->onStatusFeedback = statusCb;
            }
            return windowLevelDialog_;
        });

    registerLazyTool(QStringLiteral("tool.line_profile"), QStringLiteral("灰度剖面"),
        {DockLocation::Bottom, {}, 600, 370, true, false},
        [this, getActive, statusCb](QWidget *parent) -> QWidget * {
            if (!lineProfileDialog_) {
                lineProfileDialog_ = new LineProfileDialog(getActive, parent);
                lineProfileDialog_->onStatusFeedback = statusCb;
            }
            return lineProfileDialog_;
        });

    registerLazyTool(QStringLiteral("tool.calibration"), QStringLiteral("校准与多帧平均"),
        {DockLocation::Right, {}, 640, 500, true, false},
        [this, getActive, openWindowsGetter, createResCb, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!calibrationDialog_) {
                calibrationDialog_ = new CalibrationDialog(getActive, openWindowsGetter, createResCb, parent);
                calibrationDialog_->onStatusFeedback = statusCb;
                bindProgress(calibrationDialog_.data());
            }
            return calibrationDialog_;
        });

    registerLazyTool(QStringLiteral("tool.fft"), QStringLiteral("FFT 频域滤波"),
        {DockLocation::Right, {}, 660, 460, true, false},
        [this, getActive, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!fftDialog_) {
                fftDialog_ = new FftFilterDialog(getActive, parent);
                fftDialog_->onStatusFeedback = statusCb;
                bindProgress(fftDialog_.data());
            }
            return fftDialog_;
        });

    registerLazyTool(QStringLiteral("tool.presets"), QStringLiteral("预设配方"),
        {DockLocation::Right, {}, 820, 540, true, false},
        [this, getActive, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!presetRecipeDialog_) {
                presetRecipeDialog_ = new PresetRecipeDialog(getActive, parent);
                presetRecipeDialog_->onStatusFeedback = statusCb;
                bindProgress(presetRecipeDialog_.data());
            }
            return presetRecipeDialog_;
        });

    registerLazyTool(QStringLiteral("tool.multi_image"), QStringLiteral("多图配准与融合"),
        {DockLocation::Right, {}, 660, 540, true, false},
        [this, getActive, openWindowsGetter, createResCb, statusCb, bindProgress](QWidget *parent) -> QWidget * {
            if (!multiImageDialog_) {
                multiImageDialog_ = new MultiImageStudioDialog(getActive, openWindowsGetter, createResCb, parent);
                multiImageDialog_->onStatusFeedback = statusCb;
                bindProgress(multiImageDialog_.data());
            }
            return multiImageDialog_;
        });
}

void ImageModule::openFilterDialog(const QString &algorithmId) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.filter"))) fn();
    if (!filterDialog_) return;
    filterDialog_->openForAlgorithm(algorithmId);
    shell_.showPanel(QStringLiteral("tool.filter"));
    syncActiveImageUi();
}

void ImageModule::openMetrologySettingsDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.metrology"))) fn();
    if (!metrologyDialog_) return;
    metrologyDialog_->syncFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.metrology"));
}

void ImageModule::openMeasurementListDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.measure_list"))) fn();
    if (!measureListDialog_) return;
    measureListDialog_->refreshTable();
    shell_.showPanel(QStringLiteral("tool.measure_list"));
}

void ImageModule::openWindowLevelHistogramDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.wl_hist"))) fn();
    if (!windowLevelDialog_) return;
    windowLevelDialog_->syncFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.wl_hist"));
}

void ImageModule::openLineProfileDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.line_profile"))) fn();
    if (!lineProfileDialog_) return;
    lineProfileDialog_->refreshFromActiveWindow();
    shell_.showPanel(QStringLiteral("tool.line_profile"));
}

void ImageModule::openCalibrationDialog(int tabIndex) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.calibration"))) fn();
    if (!calibrationDialog_) return;
    calibrationDialog_->selectTab(tabIndex);
    calibrationDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.calibration"));
}

void ImageModule::openFftFilterDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.fft"))) fn();
    if (!fftDialog_) return;
    fftDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.fft"));
}

void ImageModule::openPresetRecipeDialog() {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.presets"))) fn();
    if (!presetRecipeDialog_) return;
    presetRecipeDialog_->syncActiveWindow();
    shell_.showPanel(QStringLiteral("tool.presets"));
}

void ImageModule::openMultiImageStudioDialog(int tabIndex) {
    if (auto fn = toolInitializers_.value(QStringLiteral("tool.multi_image"))) fn();
    if (!multiImageDialog_) return;
    multiImageDialog_->selectTab(tabIndex);
    multiImageDialog_->syncOpenWindows();
    shell_.showPanel(QStringLiteral("tool.multi_image"));
}

void ImageModule::setActiveToolMode(ImageCanvas::ToolMode mode) {
    activeToolMode_ = mode;
    auto *img = activeImage();
    if (!img || !img->canvas()) {
        report(shell_, QStringLiteral("请先打开或选中一个图像窗口"), true);
        syncActiveImageUi();
        return;
    }
    img->canvas()->setToolMode(mode);
    if (mode == ImageCanvas::ToolMode::Profile) {
        openLineProfileDialog();
    }
    syncActiveImageUi();
}

void ImageModule::syncActiveImageUi() {
    auto *img = activeImage();
    if (img && img->canvas() && img->canvas()->toolMode() != activeToolMode_) {
        img->canvas()->setToolMode(activeToolMode_);
    }
    const bool canUndo = img && img->canUndo();
    const bool canRedo = img && img->canRedo();
    const QString undoTip = canUndo
                                ? QStringLiteral("撤销：%1 (Ctrl+Z)").arg(img->undoText())
                                : QStringLiteral("撤销 (Ctrl+Z)");
    const QString redoTip = canRedo
                                ? QStringLiteral("重做：%1 (Ctrl+Y)").arg(img->redoText())
                                : QStringLiteral("重做 (Ctrl+Y)");
    for (QAction *a : {undoAction_.data(), advUndoAction_.data(), measureUndoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canUndo);
        a->setToolTip(undoTip);
    }
    for (QAction *a : {redoAction_.data(), advRedoAction_.data(), measureRedoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canRedo);
        a->setToolTip(redoTip);
    }
    for (QAction *a : {compareRawAction_.data(), advCompareRawAction_.data()}) {
        if (!a) continue;
        a->setEnabled(img && img->canvas() && img->canvas()->hasProcessedImage());
        const bool blocked = a->blockSignals(true);
        a->setChecked(img && img->isComparingRaw());
        a->blockSignals(blocked);
    }
    const ImageCanvas::ToolMode activeMode = activeToolMode_;
    for (auto it = toolActions_.cbegin(); it != toolActions_.cend(); ++it) {
        if (QAction *a = it.value()) {
            const bool blocked = a->blockSignals(true);
            a->setChecked(it.key() == static_cast<int>(activeMode));
            a->blockSignals(blocked);
        }
    }
    if (filterDialog_ && filterDialog_->isVisible()) filterDialog_->syncActiveWindow();
    if (metrologyDialog_ && metrologyDialog_->isVisible()) metrologyDialog_->syncFromActiveWindow();
    if (measureListDialog_ && measureListDialog_->isVisible()) measureListDialog_->refreshTable();
    if (windowLevelDialog_ && windowLevelDialog_->isVisible()) windowLevelDialog_->syncFromActiveWindow();
    if (lineProfileDialog_ && lineProfileDialog_->isVisible()) lineProfileDialog_->refreshFromActiveWindow();
    if (calibrationDialog_ && calibrationDialog_->isVisible()) calibrationDialog_->syncActiveWindow();
    if (fftDialog_ && fftDialog_->isVisible()) fftDialog_->syncActiveWindow();
    if (presetRecipeDialog_ && presetRecipeDialog_->isVisible()) presetRecipeDialog_->syncActiveWindow();
    if (multiImageDialog_ && multiImageDialog_->isVisible()) multiImageDialog_->syncOpenWindows();
}

bool ImageModule::hasDirtyDocuments() const {
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->isDirty()) return true;
        }
    }
    return false;
}

void ImageModule::discardTransientMemoryDocumentsForExit() {
    // Explicitly discarded transient Memory / LiveStream windows must NOT persist empty ghost tabs
    QStringList transientIds;
    for (const auto &docId : shell_.documentIds()) {
        if (auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId))) {
            if (win->sourceKind() == ImageWindow::SourceKind::Memory ||
                win->sourceKind() == ImageWindow::SourceKind::LiveStream) {
                transientIds.append(docId);
            }
        }
    }
    if (transientIds.isEmpty()) return;
    // Close without re-prompting since the user already confirmed exit / discard
    auto prevGuard = onUnsavedPromptOverride;
    shell_.setDocumentCloseGuard({});
    shell_.closeDocuments(transientIds, workbench::DocumentCloseReason::ApplicationExit);
    shell_.setDocumentCloseGuard([this](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
        runDocumentCloseGuard(req, std::move(finish));
    });
    onUnsavedPromptOverride = std::move(prevGuard);
}

void ImageModule::runDocumentCloseGuard(const workbench::DocumentCloseRequest &request,
                                        std::function<void(bool proceed)> finish) {
    struct TargetSnapshot {
        QString documentId;
        QPointer<ImageWindow> window;
        std::uint64_t instanceId = 0;
        std::uint64_t initialContentVersion = 0;
        std::uint64_t initialWorkingBufferId = 0;
        bool initiallyLiveStream = false;
        bool initiallyDirty = false;
        bool selectedForSave = false;
        bool authorizedDiscard = false;
        bool savedVerified = false;
        std::uint64_t postSaveContentVersion = 0;
        std::uint64_t postSaveWorkingBufferId = 0;
    };

    const bool workspaceWideClose =
        (request.reason == workbench::DocumentCloseReason::ApplicationExit ||
         request.reason == workbench::DocumentCloseReason::ReplaceLayout ||
         request.reason == workbench::DocumentCloseReason::ResetLayout);

    auto targets = std::make_shared<std::vector<TargetSnapshot>>();
    auto trackedIds = std::make_shared<QSet<QString>>();
    std::vector<UnsavedDocumentEntry> entries;
    for (const auto &docId : request.documentIds) {
        auto *win = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
        if (!win || !win->document()) continue;
        // Cancel any in-flight/pending offline filter jobs on closing targets immediately
        // (NEVER stop active live preview streams or hardware here — user may cancel!)
        win->cancelRunningFilter();

        TargetSnapshot snap;
        snap.documentId = docId;
        snap.window = win;
        snap.instanceId = win->documentInstanceId();
        snap.initialContentVersion = win->contentVersion();
        snap.initialWorkingBufferId = win->document()->workingBuffer().bufferId();
        snap.initiallyLiveStream = win->isLiveStream();
        snap.initiallyDirty = win->isDirty();
        targets->push_back(snap);
        trackedIds->insert(docId);

        if (snap.initiallyDirty) {
            UnsavedDocumentEntry e;
            e.documentId = docId;
            e.displayName = win->rawTitle();
            e.sourceKindText = (win->sourceKind() == ImageWindow::SourceKind::Memory)
                                   ? QStringLiteral("内存结果 / 快照")
                                   : QStringLiteral("已修改工作图");
            e.detailText = QStringLiteral("%1 × %2 · %3")
                               .arg(win->canvas() ? win->canvas()->imageSize().width() : 0)
                               .arg(win->canvas() ? win->canvas()->imageSize().height() : 0)
                               .arg(win->canvas() ? win->canvas()->formatDescription() : QString());
            e.selectedForSave = true;
            entries.push_back(std::move(e));
        }
    }
    if (entries.empty()) {
        if (finish) finish(true);
        return;
    }

    QString ctxTitle;
    QString ctxSummary;
    switch (request.reason) {
    case workbench::DocumentCloseReason::ApplicationExit:
        ctxTitle = QStringLiteral("退出前保存未保存图像");
        ctxSummary = QStringLiteral("以下图像存在未保存修改。取消或保存失败将中止退出，不会关闭软件或停机。");
        break;
    case workbench::DocumentCloseReason::ReplaceLayout:
        ctxTitle = QStringLiteral("恢复布局前保存未保存图像");
        ctxSummary = QStringLiteral("恢复布局将替换当前打开的图像窗口。取消或保存失败将保留当前窗口。");
        break;
    case workbench::DocumentCloseReason::ResetLayout:
        ctxTitle = QStringLiteral("重置布局前保存未保存图像");
        ctxSummary = QStringLiteral("恢复默认布局将关闭当前图像窗口。取消或保存失败将中止重置。");
        break;
    case workbench::DocumentCloseReason::FloatingWindow:
        ctxTitle = QStringLiteral("关闭浮动窗口前保存修改");
        ctxSummary = QStringLiteral("浮动窗口包含未保存的图像修改，保存始终写入当前工作像素且不覆盖源文件。");
        break;
    case workbench::DocumentCloseReason::BatchDocuments:
        ctxTitle = QStringLiteral("批量关闭图像前保存修改");
        ctxSummary = QStringLiteral("所有勾选图像顺序无损保存并通过回读校验后才会关闭；任一取消或失败将中止关闭（已保存文件保留）。");
        break;
    case workbench::DocumentCloseReason::SingleDocument:
    default:
        ctxTitle = QStringLiteral("关闭图像前保存修改");
        ctxSummary = QStringLiteral("当前图像存在未保存的像素修改，保存始终写入当前工作像素且不覆盖源文件。");
        break;
    }

    UnsavedPromptResult promptRes;
    if (onUnsavedPromptOverride) {
        promptRes = onUnsavedPromptOverride(entries, request.reason);
    } else {
        UnsavedDocumentsDialog dlg(entries, ctxTitle, ctxSummary, shell_.window());
        dlg.exec();
        promptRes = dlg.result();
    }

    // Re-verify ALL targets after the prompt/modal nested event loop!
    // Static documents enforce exact (contentVersion, workingBufferId) equality so unseen
    // edits are NEVER silently lost; transient LiveStream windows that remain clean live
    // streams may keep refreshing frames without spuriously blocking close/exit (F1).
    auto hasUnseenNewDirtyDocument = [this, workspaceWideClose, trackedIds]() -> bool {
        if (!workspaceWideClose) return false;
        for (const auto &docId : shell_.documentIds()) {
            if (trackedIds->contains(docId)) continue;
            if (auto *w = dynamic_cast<ImageWindow *>(shell_.documentWidget(docId));
                w && w->isDirty()) {
                return true;
            }
        }
        return false;
    };

    auto verifyNoTargetChangedSinceInitial = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                // Normal live preview frame updates do NOT represent unsaved static edits,
                // as long as the window remains a clean LiveStream.
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            if (cur->contentVersion() != t.initialContentVersion ||
                cur->document()->workingBuffer().bufferId() != t.initialWorkingBufferId) {
                return false;
            }
            if (!t.initiallyDirty && cur->isDirty()) return false;
        }
        return true;
    };

    if (promptRes.action == UnsavedPromptAction::Cancel) {
        if (finish) finish(false);
        return;
    }
    if (!verifyNoTargetChangedSinceInitial()) {
        report(shell_, QStringLiteral("关闭预审期间图像内容已变更，已中止关闭以保留最新修改"), true);
        if (finish) finish(false);
        return;
    }
    if (promptRes.action == UnsavedPromptAction::DiscardAll) {
        if (finish) finish(true);
        return;
    }

    // Build sequential save queue and record explicit discard authorization ONLY for
    // dirty targets the user unchecked at their exact snapshotted version.
    auto saveQueue = std::make_shared<std::vector<std::size_t>>();
    for (std::size_t i = 0; i < targets->size(); ++i) {
        auto &t = (*targets)[i];
        if (!t.initiallyDirty) continue;
        if (promptRes.selectedIdsToSave.contains(t.documentId)) {
            t.selectedForSave = true;
            saveQueue->push_back(i);
        } else {
            t.authorizedDiscard = true;
        }
    }

    auto verifyAllTargetsSafeToClose = [this, targets, hasUnseenNewDirtyDocument]() -> bool {
        if (hasUnseenNewDirtyDocument()) return false;
        for (const auto &t : *targets) {
            auto *cur = dynamic_cast<ImageWindow *>(shell_.documentWidget(t.documentId));
            if (cur != t.window.data()) return false;
            if (!cur || !cur->document()) continue;
            if (cur->documentInstanceId() != t.instanceId) return false;
            if (t.initiallyLiveStream && !t.initiallyDirty) {
                if (!cur->isLiveStream() || cur->isDirty()) return false;
                continue;
            }
            if (cur->isLiveStream()) return false;
            const std::uint64_t curVer = cur->contentVersion();
            const std::uint64_t curBuf = cur->document()->workingBuffer().bufferId();
            if (t.selectedForSave) {
                if (!t.savedVerified || cur->isDirty() ||
                    curVer != t.postSaveContentVersion ||
                    curBuf != t.postSaveWorkingBufferId) {
                    return false;
                }
            } else if (t.authorizedDiscard) {
                if (curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            } else {
                if (cur->isDirty() ||
                    curVer != t.initialContentVersion ||
                    curBuf != t.initialWorkingBufferId) {
                    return false;
                }
            }
        }
        return true;
    };

    auto stepFn = std::make_shared<std::function<void(std::size_t)>>();
    auto finishCb = std::make_shared<std::function<void(bool)>>(std::move(finish));
    // Always clear *stepFn on exit to break the shared_ptr self-capture cycle (P1-23).
    auto completeGuard = [stepFn, finishCb](bool proceed) {
        auto keepFn = std::move(*stepFn);
        *stepFn = nullptr;
        auto cb = std::move(*finishCb);
        *finishCb = nullptr;
        if (cb) cb(proceed);
    };
    *stepFn = [this, targets, saveQueue, verifyAllTargetsSafeToClose, stepFn, completeGuard](std::size_t idx) {
        if (idx >= saveQueue->size()) {
            if (!verifyAllTargetsSafeToClose()) {
                report(shell_,
                       QStringLiteral("关闭前检测到图像内容再次修改，已中止关闭以防丢失最新像素（已保存文件已保留）"),
                       true);
                completeGuard(false);
                return;
            }
            completeGuard(true);
            return;
        }
        const std::size_t targetIdx = (*saveQueue)[idx];
        auto &target = (*targets)[targetIdx];
        auto win = target.window;
        if (!win || !win->document()) {
            report(shell_, QStringLiteral("目标图像窗口状态已变更，已中止关闭"), true);
            completeGuard(false);
            return;
        }
        if (win->documentInstanceId() != target.instanceId ||
            win->contentVersion() != target.initialContentVersion ||
            win->document()->workingBuffer().bufferId() != target.initialWorkingBufferId) {
            report(shell_, QStringLiteral("等待保存期间图像内容已变更，已中止关闭以保留最新修改"), true);
            completeGuard(false);
            return;
        }

        const std::uint64_t expectedVer = target.initialContentVersion;
        const std::uint64_t expectedBufId = target.initialWorkingBufferId;
        const std::uint64_t expectedInstId = target.instanceId;

        auto afterSave = [this, targets, targetIdx, expectedVer, expectedBufId, expectedInstId,
                          idx, stepFn, completeGuard](bool saved, bool canceled, const QString &err) {
            if (canceled) {
                report(shell_, QStringLiteral("已取消保存，关闭操作已中止（此前已保存的文件已保留）"));
                completeGuard(false);
                return;
            }
            if (!saved) {
                const QString msg = err.isEmpty() ? QStringLiteral("无损保存或回读校验失败") : err;
                report(shell_, QStringLiteral("保存失败，已中止关闭：%1").arg(msg), true);
                if (!onUnsavedPromptOverride && !onSaveDocumentOverride) {
                    QMessageBox::warning(shell_.window(), QStringLiteral("保存图像失败"), msg);
                }
                completeGuard(false);
                return;
            }
            auto &t = (*targets)[targetIdx];
            if (t.window && t.window->document()) {
                const bool stillExactSavedVersion =
                    t.window->documentInstanceId() == expectedInstId &&
                    t.window->contentVersion() == expectedVer &&
                    t.window->document()->workingBuffer().bufferId() == expectedBufId &&
                    !t.window->isDirty();
                if (!stillExactSavedVersion) {
                    report(shell_,
                           QStringLiteral("保存期间图像产生了新修改，已中止关闭以防丢失最新像素（已写入磁盘的旧版本已保留）"),
                           true);
                    completeGuard(false);
                    return;
                }
                t.savedVerified = true;
                t.postSaveContentVersion = t.window->contentVersion();
                t.postSaveWorkingBufferId = t.window->document()->workingBuffer().bufferId();
            } else {
                t.savedVerified = true;
            }
            if (*stepFn) (*stepFn)(idx + 1);
            else completeGuard(false);
        };
        if (onSaveDocumentOverride) {
            onSaveDocumentOverride(win.data(), std::move(afterSave));
        } else {
            win->saveWorkingInteractiveAsync(std::move(afterSave));
        }
    };
    (*stepFn)(0);
}

void ImageModule::closeOtherImages(const QString &keepId) {
    if (!shell_.documentWidget(keepId)) return;
    QStringList targets;
    for (const auto &id : shell_.documentIds()) {
        if (id != keepId && !shell_.isDocumentPinned(id)) targets.append(id);
    }
    if (!targets.isEmpty()) {
        shell_.closeDocuments(targets, workbench::DocumentCloseReason::BatchDocuments);
    }
}

void ImageModule::registerWith(workbench::WorkbenchContext &context) {
    NotificationManager::instance().bind(shell_.notifications());
    shell_.setDocumentCloseGuard([this](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
        runDocumentCloseGuard(req, std::move(finish));
    });
    shell_.setFileDropHandler([this](const QStringList &paths) {
        for (const auto &p : paths) {
            openFile(p);
        }
    });
    context.setStatusField(QStringLiteral("active"), QStringLiteral("无图像"));
    context.setStatusField(QStringLiteral("count"), QStringLiteral("0 窗口"));
    const auto refreshDocumentStatus = [this, &context]() {
        const auto id = shell_.activeDocumentId();
        auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
        context.setStatusField(QStringLiteral("active"), image
            ? image->displayTitle()
            : QStringLiteral("无图像"));
        context.setStatusField(QStringLiteral("count"),
            QStringLiteral("%1 窗口").arg(shell_.documentIds().size()));
        syncActiveImageUi();
    };
    context.observeDocuments(shell_.window(), [this, refreshDocumentStatus](
            workbench::DocumentEvent ev, const QString &docId) {
        if (ev == workbench::DocumentEvent::Closed) {
            if (auto img = trackedImages_.take(docId)) {
                img->cancelRunningFilter();
                img->finishAllScopedTasks();
            }
        }
        refreshDocumentStatus();
        QTimer::singleShot(0, shell_.window(), refreshDocumentStatus);
    });
    registered_ &= context.addDocumentType({
        QStringLiteral("ct.image"),
        [this](const QJsonObject &state, QWidget *parent) -> QWidget * {
            const auto id = state.value(QStringLiteral("id")).toString();
            auto *image = new ImageWindow(id, parent);
            trackedImages_.insert(id, image);
            const auto source = state.value(QStringLiteral("source")).toObject();
            if (!source.isEmpty()) {
                QString error;
                if (!image->restoreSource(source, &error)) {
                    if (state.value(QStringLiteral("requireImage")).toBool()) {
                        delete image;
                        return nullptr;
                    }
                    report(shell_, QStringLiteral("恢复图像失败：%1").arg(error), true);
                }
                image->restoreViewState(state.value(QStringLiteral("view")).toObject());
            }
            image->onTitleChanged = [this, image = QPointer(image), id]() {
                if (image && shell_.documentWidget(id) == image) {
                    shell_.setDocumentTitle(id, image->displayTitle());
                }
            };
            image->onCloseRequested = [this, id]() { shell_.closeDocument(id); };
            image->onFocusRequested = [this, id]() {
                shell_.activateDocument(id);
                shell_.toggleDocumentFocus();
            };
            image->onHistoryChanged = [this, image = QPointer(image)]() {
                if (image && image == activeImage()) {
                    syncActiveImageUi();
                }
            };
            image->onViewChanged = [this, image = QPointer(image)]() {
                if (image && image == activeImage() &&
                    windowLevelDialog_ && windowLevelDialog_->isVisible()) {
                    windowLevelDialog_->syncFromActiveWindow();
                }
            };
            image->onOpenAdditionalFiles = [this](const QStringList &paths) {
                for (const auto &p : paths) openFile(p);
            };
            image->onWindowLevelPanelRequested = [this]() {
                openWindowLevelHistogramDialog();
            };
            image->onToolModeRequested = [this](ImageCanvas::ToolMode mode) {
                setActiveToolMode(mode);
            };
            auto alive = alive_;
            image->onTaskBegin = [this, alive](const QString &title, int pct, std::function<void()> onCancel) -> quint64 {
                return *alive ? shell_.beginTask(title, pct, std::move(onCancel)) : 0;
            };
            image->onTaskUpdate = [this, alive](quint64 tid, int pct, const QString &detail) {
                if (*alive) shell_.updateTask(tid, pct, detail);
            };
            image->onTaskFinish = [this, alive](quint64 tid) {
                if (*alive) shell_.finishTask(tid);
            };
            image->onFreezeLiveSnapshotRequested = [this](ImageWindow *liveWin) -> ImageWindow * {
                return createFrozenSnapshotFromLive(liveWin);
            };
            if (auto *cv = image->canvas()) {
                auto prevToolCb = cv->onToolModeChanged;
                cv->onToolModeChanged = [this, image = QPointer(image), prevToolCb](
                                            ImageCanvas::ToolMode mode) {
                    if (prevToolCb) prevToolCb(mode);
                    if (image && image == activeImage()) {
                        activeToolMode_ = mode;
                        syncActiveImageUi();
                    }
                };
                auto prevMeasCb = cv->onMeasurementsChanged;
                cv->onMeasurementsChanged = [this, image = QPointer(image), prevMeasCb]() {
                    if (prevMeasCb) prevMeasCb();
                    if (image && image == activeImage()) syncActiveImageUi();
                };
            }
            return image;
        },
        [](QWidget *widget) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            if (!image) return QJsonObject{};
            return QJsonObject{{QStringLiteral("id"), image->id()},
                               {QStringLiteral("source"), image->sourceDescriptor()},
                               {QStringLiteral("view"), image->viewStateJson()}};
        },
        [this](QWidget *widget, QMenu *menu) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            if (!image) return;
            auto *saveWork = menu->addAction(QStringLiteral("保存工作图像（无损）"));
            saveWork->setEnabled(image->hasImage() && !image->isLiveStream());
            QObject::connect(saveWork, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                if (!image) return;
                image->saveWorkingInteractiveAsync([this](bool saved, bool canceled, const QString &err) {
                    if (canceled) return;
                    if (saved) report(shell_, QStringLiteral("工作图像已无损保存并通过回读校验"));
                    else if (!err.isEmpty()) report(shell_, QStringLiteral("保存失败：%1").arg(err), true);
                });
            });
            auto *save = menu->addAction(QStringLiteral("另存为／导出图像…"));
            save->setEnabled(image->hasImage());
            QObject::connect(save, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                if (!image) return;
                QString error;
                if (!image->saveImageAs(&error) && !error.isEmpty())
                    report(shell_, QStringLiteral("保存图像失败：%1").arg(error), true);
            });
            if (!image->sourcePath().isEmpty()) {
                auto *copy = menu->addAction(QStringLiteral("复制完整路径"));
                QObject::connect(copy, &QAction::triggered, menu, [this, image = QPointer(image)]() {
                    if (!image) return;
                    QApplication::clipboard()->setText(image->sourcePath());
                    if (QApplication::clipboard()->text() != image->sourcePath())
                        report(shell_, QStringLiteral("系统剪贴板不可用"), true);
                });
                auto *folder = menu->addAction(QStringLiteral("打开所在文件夹"));
                QObject::connect(folder, &QAction::triggered, menu, [image = QPointer(image)]() {
                    if (!image) return;
                    QDesktopServices::openUrl(QUrl::fromLocalFile(
                        QFileInfo(image->sourcePath()).absolutePath()));
                });
            }
            menu->addSeparator();
            auto *others = menu->addAction(QStringLiteral("关闭其他图像窗口"));
            QObject::connect(others, &QAction::triggered, menu, [this, keepId = image->id()]() {
                closeOtherImages(keepId);
            });
            auto *all = menu->addAction(QStringLiteral("关闭全部图像窗口"));
            QObject::connect(all, &QAction::triggered, menu, [this]() {
                shell_.commands().execute(QStringLiteral("ct.image.close.all"));
            });
        },
        // R06 / P1-23: Skip unsaved Memory / LiveStream / empty windows during layout save.
        [](QWidget *widget) {
            auto *image = dynamic_cast<ImageWindow *>(widget);
            return image && !image->sourceDescriptor().isEmpty();
        }});

    fileExplorer_ = new FileExplorerPanel;
    fileExplorer_->onOpenImageRequested = [this](const QString &path) { openFile(path); };
    fileExplorer_->onOpenAsRawRequested = [this](const QString &path) { openRawFile(path); };
    registered_ &= context.addPanel(QStringLiteral("panel.files"), QStringLiteral("文件浏览"),
        fileExplorer_, {DockLocation::Left, QStringLiteral("explorer"), 248, 240});
    ensureToolPanelsRegistered(context);

    registerAction(context, QStringLiteral("ct.image.new"), QStringLiteral("新建"),
        QStringLiteral("add"), QKeySequence(QStringLiteral("Ctrl+N")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Large, {}},
        [this]() { newImage(); }, true);
    registerAction(context, QStringLiteral("ct.image.open"), QStringLiteral("打开"),
        QStringLiteral("open"), QKeySequence(QStringLiteral("Ctrl+O")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Large, {}},
        [this]() {
            // Native Windows multi-select file dialog supporting all CT & custom formats
            const auto paths = QFileDialog::getOpenFileNames(shell_.window(),
                QStringLiteral("打开 CT / 图像（支持多选）"),
                AppSettings::instance().lastImageDirectory(),
                io::openImageDialogFilter());
            for (const auto &path : paths) openFile(path);
        }, true);
    registerAction(context, QStringLiteral("ct.image.open_raw"), QStringLiteral("导入自定义/RAW"),
        QStringLiteral("document_table"), QKeySequence(QStringLiteral("Ctrl+Shift+O")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Small, {}},
        [this]() {
            const QString path = QFileDialog::getOpenFileName(shell_.window(),
                QStringLiteral("选择自定义格式 / RAW 图像"),
                AppSettings::instance().lastImageDirectory(),
                QStringLiteral("所有文件 (*.*);;原始二进制 (*.raw *.bin *.img *.vol)"));
            if (!path.isEmpty()) openRawFile(path);
        });
    registerAction(context, QStringLiteral("ct.image.files"), QStringLiteral("文件浏览"),
        QStringLiteral("folder_open"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Large, {}},
        [this]() {
            shell_.setPanelVisible(QStringLiteral("panel.files"),
                                   !shell_.isPanelVisible(QStringLiteral("panel.files")));
        });
    registerAction(context, QStringLiteral("ct.image.demo"), QStringLiteral("全部示例"),
        QStringLiteral("image"), {},
        {QStringLiteral("文件"), QStringLiteral("示例图像"), CommandSize::MenuOnly,
         QStringLiteral("示例图像")}, [this]() { openDemoImages(); });
    for (int i = 0; i < demo::kSampleCount; ++i)
        registerAction(context, QStringLiteral("ct.image.sample.%1").arg(i),
            QStringLiteral("示例 %1").arg(QChar('A' + i)), QStringLiteral("image"), {},
            {QStringLiteral("文件"), QStringLiteral("示例图像"), CommandSize::MenuOnly,
             QStringLiteral("示例图像")}, [this, i]() { openSample(i); });
    registerAction(context, QStringLiteral("ct.image.save"), QStringLiteral("保存图像"),
        QStringLiteral("save"), QKeySequence(QStringLiteral("Ctrl+Shift+S")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                if (img->isLiveStream()) {
                    report(shell_, QStringLiteral("实时采集预览请先执行快照或使用「另存为／导出」"));
                    return;
                }
                img->saveWorkingInteractiveAsync([this](bool saved, bool canceled, const QString &err) {
                    if (canceled) return;
                    if (saved) report(shell_, QStringLiteral("工作图像已无损保存并通过回读校验"));
                    else if (!err.isEmpty()) report(shell_, QStringLiteral("保存图像失败：%1").arg(err), true);
                });
            }
        });
    registerAction(context, QStringLiteral("ct.image.save_as"), QStringLiteral("另存为"),
        QStringLiteral("save_copy"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                QString err;
                if (!img->saveImageAs(&err) && !err.isEmpty()) {
                    report(shell_, QStringLiteral("保存图像失败：%1").arg(err), true);
                }
            }
        });
    registerAction(context, QStringLiteral("ct.image.close"), QStringLiteral("关闭当前"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+W")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")},
        [this]() { shell_.closeDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.image.close.all"), QStringLiteral("关闭全部"),
        QStringLiteral("dismiss"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")}, [this]() {
            QStringList targets;
            for (const auto &id : shell_.documentIds()) {
                if (!shell_.isDocumentPinned(id)) targets.append(id);
            }
            if (targets.isEmpty()) return;
            if (targets.size() > 1 && AppSettings::instance().confirmCloseMultipleImages() &&
                !hasDirtyDocuments() &&
                QMessageBox::question(shell_.window(), QStringLiteral("关闭图像"),
                    QStringLiteral("关闭全部 %1 个图像窗口？").arg(targets.size()))
                    != QMessageBox::Yes) return;
            shell_.closeDocuments(targets, workbench::DocumentCloseReason::BatchDocuments);
        });
    registerAction(context, QStringLiteral("ct.image.close.others"), QStringLiteral("关闭其他"),
        QStringLiteral("dismiss"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")}, [this]() {
            closeOtherImages(shell_.activeDocumentId());
        });
    registerAction(context, QStringLiteral("ct.image.fit"), QStringLiteral("适应窗口"),
        QStringLiteral("resize_image"), QKeySequence(QStringLiteral("Ctrl+0")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Large, {}},
        [this]() { if (auto *image = activeImage()) image->canvas()->fitToWindow(); });
    registerAction(context, QStringLiteral("ct.image.actual"), QStringLiteral("原始比例"),
        QStringLiteral("full_screen_maximize"), QKeySequence(QStringLiteral("Ctrl+1")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Large, {}},
        [this]() { if (auto *image = activeImage()) image->canvas()->actualSize(); });
    registerAction(context, QStringLiteral("ct.image.zoom_in"), QStringLiteral("放大图像"),
        QStringLiteral("zoom_in"), QKeySequence(QStringLiteral("Ctrl+=")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Small, {}},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                auto st = image->canvas()->viewState();
                st.zoom = std::min(64.0, st.zoom * 1.25);
                image->canvas()->setViewState(st);
            }
        });
    registerAction(context, QStringLiteral("ct.image.zoom_out"), QStringLiteral("缩小图像"),
        QStringLiteral("zoom_out"), QKeySequence(QStringLiteral("Ctrl+-")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Small, {}},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                auto st = image->canvas()->viewState();
                st.zoom = std::max(0.02, st.zoom / 1.25);
                image->canvas()->setViewState(st);
            }
        });
    registerAction(context, QStringLiteral("ct.image.crosshair"), QStringLiteral("十字焦点"),
        QStringLiteral("my_location"), QKeySequence(QStringLiteral("Ctrl+Alt+X")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Small, {}},
        [this]() {
            if (auto *image = activeImage(); image && image->canvas() && image->hasImage()) {
                image->canvas()->setCrosshairEnabled(!image->canvas()->crosshairConfig().enabled);
            }
        });
    registerAction(context, QStringLiteral("ct.image.focus"), QStringLiteral("专注当前图像"),
        QStringLiteral("arrow_maximize"), QKeySequence(QStringLiteral("F11")),
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Small, {}},
        [this]() { shell_.toggleDocumentFocus(); });

    // =========================================================================
    // Dedicated Top-Level Ribbon Page 3: 图像增强与校准
    // =========================================================================
    const QString kEnhancePage = QStringLiteral("图像增强与校准");
    const QString kAdvancedPage = QStringLiteral("高级复原与融合");

    // Group: 校准与平均
    registerAction(context, QStringLiteral("ct.calib.dark"), QStringLiteral("暗场校正"),
        QStringLiteral("brightness_low"), QKeySequence(QStringLiteral("Ctrl+Alt+D")),
        {kEnhancePage, QStringLiteral("校准与平均"), CommandSize::Small, {}},
        [this]() { openCalibrationDialog(0); });
    registerAction(context, QStringLiteral("ct.calib.flat"), QStringLiteral("平场校正"),
        QStringLiteral("brightness_high"), {},
        {kEnhancePage, QStringLiteral("校准与平均"), CommandSize::Small, {}},
        [this]() { openCalibrationDialog(0); });
    registerAction(context, QStringLiteral("ct.calib.defect"), QStringLiteral("坏点校正"),
        QStringLiteral("border_all"), {},
        {kEnhancePage, QStringLiteral("校准与平均"), CommandSize::Small, {}},
        [this]() { openCalibrationDialog(1); });
    registerAction(context, QStringLiteral("ct.calib.average"), QStringLiteral("多帧平均"),
        QStringLiteral("image_multiple"), {},
        {kEnhancePage, QStringLiteral("校准与平均"), CommandSize::Small, {}},
        [this]() { openCalibrationDialog(2); });

    // Group: 显示与直方图
    auto *wlHistAct = registerAction(context, QStringLiteral("ct.display.wl_hist"), QStringLiteral("窗宽映射"),
        QStringLiteral("data_histogram"), QKeySequence(QStringLiteral("Ctrl+Alt+W")),
        {kEnhancePage, QStringLiteral("显示与直方图"), CommandSize::Large, {}},
        [this]() { openWindowLevelHistogramDialog(); });
    if (wlHistAct) wlHistAct->setToolTip(QStringLiteral("窗宽窗位 · Gamma · 交互式灰度直方图"));
    registerAction(context, QStringLiteral("ct.display.auto_wl"), QStringLiteral("自动窗宽窗位"),
        QStringLiteral("wand"), QKeySequence(QStringLiteral("Ctrl+Alt+A")),
        {kEnhancePage, QStringLiteral("显示与直方图"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage(); img && img->canvas() && img->hasImage()) {
                const auto &s = AppSettings::instance();
                img->canvas()->autoWindowLevel(s.autoWlLowPercent() / 100.0, s.autoWlHighPercent() / 100.0);
                syncActiveImageUi();
            }
        });
    registerAction(context, QStringLiteral("ct.display.invert"), QStringLiteral("显示反转"),
        QStringLiteral("color"), QKeySequence(QStringLiteral("Ctrl+Alt+I")),
        {kEnhancePage, QStringLiteral("显示与直方图"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage(); img && img->canvas() && img->hasImage()) {
                const auto st = img->canvas()->viewState();
                img->canvas()->applyWindowLevel(st.center, st.width, st.gamma, !st.invert);
                syncActiveImageUi();
            }
        });
    registerAction(context, QStringLiteral("ct.proc.enhance.invert"), QStringLiteral("像素反相"),
        QStringLiteral("image_edit"), {},
        {kEnhancePage, QStringLiteral("显示与直方图"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage(); img && img->hasImage()) {
                img->applyFilterAsync(QStringLiteral("enhance.invert"), {}, false, {},
                                      [this](const proc::FilterExecutionResult &res) {
                                          report(shell_, res.ok ? res.summary : res.errorMessage, !res.ok);
                                          syncActiveImageUi();
                                      });
            }
        });

    // Dynamically populate Page 3 algorithms from ImageFilterRegistry
    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || !algo->exposeInGenericRibbon() || algo->ribbonPage() != kEnhancePage) continue;
        const QString cmdId = QStringLiteral("ct.proc.") + algo->id();
        auto *algoAct = registerAction(
            context, cmdId, algo->displayName(), algo->iconName(), {},
            {kEnhancePage, algo->ribbonGroup(), CommandSize::Small, {}},
            [this, id = algo->id()]() { openFilterDialog(id); });
        if (algoAct) {
            algoAct->setToolTip(algo->displayName() + QStringLiteral(" — ") + algo->description());
        }
    }

    // Group: 预设与历史 (Page 3)
    registerAction(
        context, QStringLiteral("ct.proc.presets"), QStringLiteral("预设配方"),
        QStringLiteral("bookmark_multiple"), QKeySequence(QStringLiteral("Ctrl+Alt+B")),
        {kEnhancePage, QStringLiteral("预设与历史"), CommandSize::Large, {}},
        [this]() { openPresetRecipeDialog(); });
    undoAction_ = registerAction(
        context, QStringLiteral("ct.proc.undo"), QStringLiteral("撤销"),
        QStringLiteral("arrow_undo"), QKeySequence::Undo,
        {kEnhancePage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                if (!img->undo()) {
                    report(shell_, QStringLiteral("当前图像窗口没有可撤销的操作"));
                }
                syncActiveImageUi();
            }
        });
    redoAction_ = registerAction(
        context, QStringLiteral("ct.proc.redo"), QStringLiteral("重做"),
        QStringLiteral("arrow_redo"), QKeySequence::Redo,
        {kEnhancePage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                if (!img->redo()) {
                    report(shell_, QStringLiteral("当前图像窗口没有可重做的操作"));
                }
                syncActiveImageUi();
            }
        });
    compareRawAction_ = registerAction(
        context, QStringLiteral("ct.proc.compare"), QStringLiteral("原图对比"),
        QStringLiteral("eye"), QKeySequence(QStringLiteral("Ctrl+Alt+C")),
        {kEnhancePage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                img->toggleCompareRaw();
                syncActiveImageUi();
            }
        });
    if (compareRawAction_) compareRawAction_->setCheckable(true);

    registerAction(
        context, QStringLiteral("ct.proc.reset"), QStringLiteral("还原原图"),
        QStringLiteral("arrow_reset"), {},
        {kEnhancePage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                if (img->isLiveStream()) {
                    report(shell_, QStringLiteral("实时采集窗口不支持像素级还原原图（可在校准/滤波面板关闭实时预览处理）"));
                    return;
                }
                img->resetToRawUndoable();
                report(shell_, QStringLiteral("已还原当前图像至原始像素（支持 Ctrl+Z 撤销）"));
                syncActiveImageUi();
            }
        });

    // =========================================================================
    // Dedicated Top-Level Ribbon Page 4: 高级复原与融合
    // =========================================================================
    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo || !algo->exposeInGenericRibbon() || algo->ribbonPage() != kAdvancedPage) continue;
        const QString cmdId = QStringLiteral("ct.proc.") + algo->id();
        const CommandSize sz =
            (algo->id() == QStringLiteral("restore.deconv") ||
             algo->id() == QStringLiteral("morph.ops"))
                ? CommandSize::Large
                : CommandSize::Small;
        QString label = algo->displayName();
        if (algo->id() == QStringLiteral("morph.ops")) label = QStringLiteral("形态学");
        else if (algo->id() == QStringLiteral("restore.deconv")) label = QStringLiteral("反卷积");
        auto *algoAct = registerAction(
            context, cmdId, label, algo->iconName(), {},
            {kAdvancedPage, algo->ribbonGroup(), sz, {}},
            [this, id = algo->id()]() { openFilterDialog(id); });
        if (algoAct) {
            algoAct->setToolTip(algo->displayName() + QStringLiteral(" — ") + algo->description());
        }
    }

    auto *fftAct = registerAction(
        context, QStringLiteral("ct.proc.freq.fft"), QStringLiteral("FFT 滤波"),
        QStringLiteral("pulse"), QKeySequence(QStringLiteral("Ctrl+Alt+F")),
        {kAdvancedPage, QStringLiteral("频域与形态学"), CommandSize::Large, {}},
        [this]() { openFftFilterDialog(); });
    if (fftAct) fftAct->setToolTip(QStringLiteral("2D 傅里叶频谱与频域陷波/带通滤波"));
    registerAction(
        context, QStringLiteral("ct.multi.register"), QStringLiteral("图像配准"),
        QStringLiteral("dual_screen"), {},
        {kAdvancedPage, QStringLiteral("复原与多图融合"), CommandSize::Large, {}},
        [this]() { openMultiImageStudioDialog(0); });
    registerAction(
        context, QStringLiteral("ct.multi.stitch"), QStringLiteral("图像拼接"),
        QStringLiteral("slide_grid"), {},
        {kAdvancedPage, QStringLiteral("复原与多图融合"), CommandSize::Large, {}},
        [this]() { openMultiImageStudioDialog(1); });
    registerAction(
        context, QStringLiteral("ct.multi.hdr"), QStringLiteral("HDR 融合"),
        QStringLiteral("merge"), {},
        {kAdvancedPage, QStringLiteral("复原与多图融合"), CommandSize::Large, {}},
        [this]() { openMultiImageStudioDialog(2); });

    registerAction(
        context, QStringLiteral("ct.proc.adv.presets"), QStringLiteral("预设配方"),
        QStringLiteral("bookmark_multiple"), {},
        {kAdvancedPage, QStringLiteral("预设与历史"), CommandSize::Large, {}},
        [this]() { openPresetRecipeDialog(); });
    advUndoAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.undo"), QStringLiteral("撤销"),
        QStringLiteral("arrow_undo"), {},
        {kAdvancedPage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) { img->undo(); syncActiveImageUi(); }
        });
    advRedoAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.redo"), QStringLiteral("重做"),
        QStringLiteral("arrow_redo"), {},
        {kAdvancedPage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) { img->redo(); syncActiveImageUi(); }
        });
    advCompareRawAction_ = registerAction(
        context, QStringLiteral("ct.proc.adv.compare"), QStringLiteral("原图对比"),
        QStringLiteral("eye"), {},
        {kAdvancedPage, QStringLiteral("预设与历史"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) { img->toggleCompareRaw(); syncActiveImageUi(); }
        });
    if (advCompareRawAction_) advCompareRawAction_->setCheckable(true);

    // =========================================================================
    // Dedicated Top-Level Ribbon Page 5: 测量工具 (NO left dock panel!)
    // Dynamically populated from MeasurementToolRegistry.
    // =========================================================================
    auto *panAct = registerAction(
        context, QStringLiteral("ct.measure.pan"), QStringLiteral("浏览/选择"),
        QStringLiteral("cursor"), QKeySequence(Qt::Key_Escape),
        {QStringLiteral("测量工具"), QStringLiteral("几何测量"), CommandSize::Large, {}},
        [this]() { setActiveToolMode(ImageCanvas::ToolMode::Pan); });
    if (panAct) {
        panAct->setCheckable(true);
        panAct->setChecked(true);
        toolActions_.insert(static_cast<int>(ImageCanvas::ToolMode::Pan), panAct);
    }

    const auto kindToToolMode = [](proc::MeasurementKind kind) -> ImageCanvas::ToolMode {
        switch (kind) {
        case proc::MeasurementKind::Line: return ImageCanvas::ToolMode::Line;
        case proc::MeasurementKind::Profile: return ImageCanvas::ToolMode::Profile;
        case proc::MeasurementKind::Angle: return ImageCanvas::ToolMode::Angle;
        case proc::MeasurementKind::Circle: return ImageCanvas::ToolMode::Circle;
        case proc::MeasurementKind::Ellipse: return ImageCanvas::ToolMode::Ellipse;
        case proc::MeasurementKind::Rectangle: return ImageCanvas::ToolMode::Rectangle;
        case proc::MeasurementKind::Polygon: return ImageCanvas::ToolMode::Polygon;
        }
        return ImageCanvas::ToolMode::Pan;
    };

    for (const auto &tool : proc::MeasurementToolRegistry::instance().all()) {
        if (!tool) continue;
        const auto mode = kindToToolMode(tool->kind());
        const CommandSize sz =
            (tool->kind() == proc::MeasurementKind::Line ||
             tool->kind() == proc::MeasurementKind::Profile ||
             tool->kind() == proc::MeasurementKind::Angle)
                ? CommandSize::Large
                : CommandSize::Small;
        QKeySequence toolShortcut;
        switch (tool->kind()) {
        case proc::MeasurementKind::Line: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+L")); break;
        case proc::MeasurementKind::Profile: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+P")); break;
        case proc::MeasurementKind::Angle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+N")); break;
        case proc::MeasurementKind::Circle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+O")); break;
        case proc::MeasurementKind::Ellipse: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+E")); break;
        case proc::MeasurementKind::Rectangle: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+R")); break;
        case proc::MeasurementKind::Polygon: toolShortcut = QKeySequence(QStringLiteral("Ctrl+Alt+G")); break;
        }
        auto *toolAct = registerAction(
            context, QStringLiteral("ct.") + tool->id(), tool->displayName(),
            tool->iconName(), toolShortcut,
            {QStringLiteral("测量工具"), QStringLiteral("几何测量"), sz, {}},
            [this, mode]() { setActiveToolMode(mode); });
        if (toolAct) {
            toolAct->setCheckable(true);
            toolAct->setToolTip(tool->tooltip());
            toolActions_.insert(static_cast<int>(mode), toolAct);
        }
    }

    registerAction(
        context, QStringLiteral("ct.measure.settings"), QStringLiteral("寻边标定"),
        QStringLiteral("wrench"), QKeySequence(QStringLiteral("Ctrl+Alt+K")),
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Large, {}},
        [this]() { openMetrologySettingsDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.list"), QStringLiteral("测量列表"),
        QStringLiteral("document_table"), QKeySequence(QStringLiteral("Ctrl+Alt+M")),
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Large, {}},
        [this]() { openMeasurementListDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.profile_chart"), QStringLiteral("剖面曲线"),
        QStringLiteral("data_trending"), {},
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Small, {}},
        [this]() { openLineProfileDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.clear"), QStringLiteral("清空测量"),
        QStringLiteral("eraser"), {},
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                img->clearMeasurementsUndoable();
                report(shell_, QStringLiteral("已清空当前图像窗口的全部测量项（支持 Ctrl+Z 撤销）"));
                syncActiveImageUi();
            }
        });

    measureUndoAction_ = registerAction(
        context, QStringLiteral("ct.measure.undo"), QStringLiteral("撤销"),
        QStringLiteral("arrow_undo"), {},
        {QStringLiteral("测量工具"), QStringLiteral("撤销与重做"), CommandSize::Large, {}},
        [this]() {
            if (auto *img = activeImage()) {
                img->undo();
                syncActiveImageUi();
            }
        });
    measureRedoAction_ = registerAction(
        context, QStringLiteral("ct.measure.redo"), QStringLiteral("重做"),
        QStringLiteral("arrow_redo"), {},
        {QStringLiteral("测量工具"), QStringLiteral("撤销与重做"), CommandSize::Large, {}},
        [this]() {
            if (auto *img = activeImage()) {
                img->redo();
                syncActiveImageUi();
            }
        });

    registerAction(context, QStringLiteral("ct.workspace.split.right"), QStringLiteral("左右分屏"),
        QStringLiteral("split_horizontal"), {},
        {QStringLiteral("工作区"), QStringLiteral("分屏与窗口"), CommandSize::Large, {}},
        [this]() { shell_.splitDocument(shell_.activeDocumentId(), Qt::Horizontal); });
    registerAction(context, QStringLiteral("ct.workspace.split.bottom"), QStringLiteral("上下分屏"),
        QStringLiteral("split_vertical"), {},
        {QStringLiteral("工作区"), QStringLiteral("分屏与窗口"), CommandSize::Large, {}},
        [this]() { shell_.splitDocument(shell_.activeDocumentId(), Qt::Vertical); });
    registerAction(context, QStringLiteral("ct.workspace.float"), QStringLiteral("浮动当前"),
        QStringLiteral("window_new"), {},
        {QStringLiteral("工作区"), QStringLiteral("分屏与窗口"), CommandSize::MenuOnly,
         QStringLiteral("窗口位置")},
        [this]() { shell_.floatDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.workspace.dock"), QStringLiteral("重新停靠"),
        QStringLiteral("window"), {},
        {QStringLiteral("工作区"), QStringLiteral("分屏与窗口"), CommandSize::MenuOnly,
         QStringLiteral("窗口位置")},
        [this]() { shell_.dockDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.image.next_tab"), QStringLiteral("下一图像窗口"),
        QStringLiteral("arrow_sync"), QKeySequence(QStringLiteral("Ctrl+Tab")),
        {QStringLiteral("工作区"), QStringLiteral("分屏与窗口"), CommandSize::MenuOnly,
         QStringLiteral("窗口位置")},
        [this]() {
            const auto ids = shell_.documentIds();
            if (ids.size() < 2) return;
            const int cur = ids.indexOf(shell_.activeDocumentId());
            shell_.activateDocument(ids[(cur + 1) % ids.size()]);
        });
    registerAction(context, QStringLiteral("ct.workspace.save"), QStringLiteral("保存布局"),
        QStringLiteral("save"), QKeySequence(QStringLiteral("Ctrl+S")),
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Large, {}},
        [this]() {
            int skippedTransient = 0;
            for (const auto &id : shell_.documentIds()) {
                if (auto *img = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
                    img && img->sourceDescriptor().isEmpty()) {
                    ++skippedTransient;
                }
            }
            QString error;
            const bool ok = shell_.saveLayout(&error);
            if (!ok) {
                report(shell_, QStringLiteral("布局保存失败：%1").arg(error), true);
            } else if (skippedTransient > 0) {
                report(shell_,
                       QStringLiteral("布局已保存（已自动跳过 %1 个未保存的临时/实时图像窗口）")
                           .arg(skippedTransient),
                       false);
            } else {
                report(shell_, QStringLiteral("布局已保存"), false);
            }
        }, true);
    shell_.commands().setShortcutLocked(QStringLiteral("ct.workspace.save"), true);
    registerAction(context, QStringLiteral("ct.workspace.restore"), QStringLiteral("恢复布局"),
        QStringLiteral("arrow_undo"), QKeySequence(QStringLiteral("Ctrl+Shift+R")),
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Small, {}},
        [this]() {
            shell_.restoreLayout([this](bool ok, const QString &error) {
                if (ok) {
                    report(shell_, QStringLiteral("布局已恢复"), false);
                } else if (!error.isEmpty()) {
                    report(shell_, QStringLiteral("布局恢复失败：%1").arg(error), true);
                }
            });
        });
    registerAction(context, QStringLiteral("ct.workspace.reset"), QStringLiteral("恢复默认布局"),
        QStringLiteral("arrow_undo"), {},
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Small, {}},
        [this]() {
            shell_.resetToDefaultLayout([this](bool ok) {
                if (ok) report(shell_, QStringLiteral("已恢复默认布局"), false);
            });
        });
    registerAction(context, QStringLiteral("ct.app.quit"), QStringLiteral("退出"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+Q")),
        {QStringLiteral("文件"), QStringLiteral("应用"), CommandSize::Small, {}},
        [this]() {
            if (onQuitRequested) onQuitRequested();
            else shell_.window()->close();
        });
    shell_.setDocumentHostAddAction(context.commands().action(
        QStringLiteral("ct.image.new")));
    syncActiveImageUi();
}

DeviceModule::DeviceModule(workbench::WorkbenchShell &shell,
                           acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {
    if (!runtime_) {
        ownedRuntime_ = std::make_unique<acq::AcquisitionRuntime>();
        runtime_ = ownedRuntime_.get();
    }
}

DeviceModule::~DeviceModule() {
    alive_->store(false, std::memory_order_release);
    if (safetyBanner_) {
        safetyBanner_->onRequestBeamOff = {};
        safetyBanner_->onRequestFaultReset = {};
        if (shell_.topBannerWidget() == safetyBanner_.data()) {
            shell_.setTopBannerWidget(nullptr);
        }
        safetyBanner_.clear();
    }
    if (activeScanTaskId_ != 0) {
        shell_.finishTask(activeScanTaskId_);
        activeScanTaskId_ = 0;
    }
    if (runtime_) {
        runtime_->acquisition().setStateChangedCallback({});
    }
    if (pollTimer_) {
        pollTimer_->stop();
        pollTimer_->disconnect();
        delete pollTimer_;
    }
    if (switchWorker_.joinable()) {
        switchWorker_.join();
    }
    if (beamOffWorker_.joinable()) {
        beamOffWorker_.join();
    }
    if (faultResetWorker_.joinable()) {
        faultResetWorker_.join();
    }
}

QString DeviceModule::moduleId() const { return QStringLiteral("ct.devices"); }

SafetyStatusBanner *DeviceModule::safetyBanner() const { return safetyBanner_.data(); }

void DeviceModule::triggerAsyncBeamOff() {
    if (!runtime_) return;
    runtime_->acquisition().requestStopOrAbort("Operator emergency X-Ray OFF");
    if (beamOffInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (safetyBanner_) {
        safetyBanner_->setBusyFlags(true, faultResetInFlight_.load(std::memory_order_acquire));
    }
    if (beamOffWorker_.joinable()) {
        beamOffWorker_.join();
    }
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    beamOffWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().manualXRayOffAll();
        beamOffInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (safetyBanner_) {
                        safetyBanner_->setBusyFlags(false, faultResetInFlight_.load(std::memory_order_acquire));
                    }
                    report(shell_, res.ok() ? QStringLiteral("双源 X-Ray 已全部关束确认")
                                            : QString::fromUtf8(res.error.message.c_str()),
                           !res.ok());
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceModule::triggerAsyncFaultReset() {
    if (!runtime_) return;
    if (faultResetInFlight_.exchange(true, std::memory_order_acq_rel)) return;
    if (safetyBanner_) {
        safetyBanner_->setBusyFlags(beamOffInFlight_.load(std::memory_order_acquire), true);
    }
    if (faultResetWorker_.joinable()) {
        faultResetWorker_.join();
    }
    auto alive = alive_;
    acq::AcquisitionRuntime *rt = runtime_;
    faultResetWorker_ = std::thread([this, alive, rt]() {
        const auto res = rt->devices().resetDeviceFaultsAndRecover();
        faultResetInFlight_.store(false, std::memory_order_release);
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, alive, res]() {
                    if (!alive->load(std::memory_order_acquire)) return;
                    if (safetyBanner_) {
                        safetyBanner_->setBusyFlags(beamOffInFlight_.load(std::memory_order_acquire), false);
                    }
                    report(shell_, res.ok() ? QStringLiteral("硬件故障已复位")
                                            : QString::fromUtf8(res.error.message.c_str()),
                           !res.ok());
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    });
}

void DeviceModule::refreshPanelsAndLiveStream(workbench::WorkbenchContext *context) {
    if (!runtime_) return;
    const bool busy = runtime_->acquisition().isRunningOrPaused() || switchingInFlight_.load();

    // Adaptive poll rate: 20 Hz (50 ms) for smooth live preview while acquiring;
    // relax to 400 ms when idle so background polling never stalls the GUI thread.
    if (pollTimer_) {
        const int targetInterval = busy ? 50 : 400;
        if (pollTimer_->interval() != targetInterval) {
            pollTimer_->setInterval(targetInterval);
        }
    }

    // Decouple telemetry panel refresh from 20 Hz preview frame pull:
    // refresh panels at 5 Hz (every 4th tick) while actively acquiring, or every tick when idle/forced.
    const bool refreshTelemetry = (context != nullptr) || !busy || ((telemetryDivider_++ % 4) == 0);
    if (refreshTelemetry) {
        updateHardwareStatusPills(shell_, *runtime_);
        if (runtime_->acquisition().isRunningOrPaused()) {
            const auto sum = runtime_->acquisition().activeRunSummary();
            int pct = -1;
            QString detail;
            if (sum.has_value() && sum->counts.plannedSamples > 0) {
                pct = static_cast<int>(std::min<std::uint64_t>(
                    100, (sum->counts.persistedSamples * 100) / sum->counts.plannedSamples));
                detail = QStringLiteral("%1/%2")
                             .arg(sum->counts.persistedSamples)
                             .arg(sum->counts.plannedSamples);
            }
            if (activeScanTaskId_ == 0) {
                activeScanTaskId_ = shell_.beginTask(
                    QStringLiteral("图像采集"), pct, [this]() {
                        if (runtime_) {
                            runtime_->acquisition().requestStopOrAbort("操作员通过状态栏进度条终止采集");
                        }
                    });
            }
            shell_.updateTask(activeScanTaskId_, pct, detail);
        } else if (activeScanTaskId_ != 0) {
            shell_.finishTask(activeScanTaskId_);
            activeScanTaskId_ = 0;
        }
        if (source_ && source_->isVisible()) source_->refreshFromRuntime();
        if (detector_ && detector_->isVisible()) detector_->refreshFromRuntime();
        if (motion_ && motion_->isVisible()) motion_->refreshFromRuntime();
        if (scan_ && scan_->isVisible()) scan_->refreshFromRuntime();
        if (safetyBanner_) safetyBanner_->refreshFromRuntime();
    }

    // Coalesce queued preview frames down to the most recent frame (20 Hz UI budget)
    std::optional<acq::PreviewImagePacket> latest;
    while (auto pkt = runtime_->acquisition().takeLatestPreview()) {
        latest = std::move(pkt);
    }
    if (latest.has_value() && latest->pixels && !latest->pixels->empty() &&
        latest->width > 0 && latest->height > 0) {
        const QString liveId = QStringLiteral("image.live");
        const QString liveTitle = QStringLiteral("实时采集 · %1")
                                      .arg(QString::fromLatin1(acq::toString(latest->pair)));
        if (!shell_.documentWidget(liveId)) {
            shell_.openDocument(QStringLiteral("ct.image"), liveId, liveTitle,
                                {{QStringLiteral("id"), liveId}});
        }
        if (auto *liveWindow = dynamic_cast<ImageWindow *>(shell_.documentWidget(liveId))) {
            // Zero-copy handoff of PreviewImagePacket external owner to off-UI LivePreviewPipeline!
            imaging::LivePreviewInput liveIn;
            liveIn.rawBuffer = imaging::ImageBuffer::wrapMono16Owner(
                latest->width, latest->height, latest->validBits, latest->pixels,
                imaging::IntensitySemantics::RawDetectorCounts);
            liveIn.identity.runId = latest->runId;
            liveIn.identity.pairId = static_cast<int>(latest->pair);
            liveIn.identity.epoch = latest->epoch;
            liveIn.identity.sampleSequence = latest->sampleSequence;
            liveIn.identity.positionOrAngle = latest->positionOrAngle;
            liveIn.streamTitle = liveTitle;
            liveIn.streamMeta = QString::fromUtf8(latest->caption.c_str());
            liveWindow->submitLiveStreamPacket(std::move(liveIn));
        }
    }
}

void DeviceModule::registerWith(workbench::WorkbenchContext &context) {
    safetyBanner_ = new SafetyStatusBanner(runtime_);
    safetyBanner_->onRequestBeamOff = [this]() { triggerAsyncBeamOff(); };
    safetyBanner_->onRequestFaultReset = [this]() { triggerAsyncFaultReset(); };
    shell_.setTopBannerWidget(safetyBanner_);

    source_ = new SourceControlPanel(runtime_);
    detector_ = new DetectorAuxPanel(runtime_);
    motion_ = new MotionControlPanel(runtime_);
    scan_ = new ScanRecipePanel(runtime_);

    const auto feedback = [this](const QString &msg, bool err) {
        report(shell_, msg, err);
    };
    source_->onStatusFeedback = feedback;
    detector_->onStatusFeedback = feedback;
    motion_->onStatusFeedback = feedback;
    scan_->onStatusFeedback = feedback;

    // #4: Non-blocking asynchronous transactional pair switch!
    source_->onRequestPairSwitch = [this](acq::PairId target) -> bool {
        if (!runtime_) return false;
        if (switchingInFlight_.load()) {
            report(shell_, QStringLiteral("组合切换正在执行中，请稍候…"), true);
            return false;
        }
        if (runtime_->acquisition().isRunningOrPaused()) {
            const auto ans = QMessageBox::question(
                shell_.window(),
                QStringLiteral("切换工作组合确认"),
                QStringLiteral("当前采集任务正在运行。\n"
                               "切换工作组合前必须安全中止当前任务、确认双源关束并停止所有运动轴。\n"
                               "是否立即安全中止并切换至 %1？")
                    .arg(QString::fromLatin1(acq::toString(target))));
            if (ans != QMessageBox::Yes) {
                report(shell_, QStringLiteral("已取消工作组合切换，当前任务继续运行"));
                return false;
            }
        }
        if (switchWorker_.joinable()) {
            switchWorker_.join();
        }
        switchingInFlight_ = true;
        if (source_) source_->setEnabled(false);
        if (scan_) scan_->setEnabled(false);
        report(shell_, QStringLiteral("正在安全停止设备并切换至 %1…")
                           .arg(QString::fromLatin1(acq::toString(target))));

        auto alive = alive_;
        acq::AcquisitionRuntime *rt = runtime_;
        switchWorker_ = std::thread([this, alive, rt, target]() {
            const auto res = rt->devices().requestSwitchPair(target, true);
            switchingInFlight_ = false;
            if (auto *app = QCoreApplication::instance()) {
                QMetaObject::invokeMethod(
                    app,
                    [this, alive, target, res]() {
                        if (!alive->load(std::memory_order_acquire)) return;
                        if (source_) source_->setEnabled(true);
                        if (scan_) scan_->setEnabled(true);
                        report(shell_,
                               res.ok()
                                   ? QStringLiteral("已切换至工作组合 %1")
                                         .arg(QString::fromLatin1(acq::toString(target)))
                                   : QString::fromUtf8(res.error.message.c_str()),
                               !res.ok());
                        refreshPanelsAndLiveStream();
                    },
                    Qt::QueuedConnection);
            }
        });
        return true;
    };

    registered_ &= context.addPanel(QStringLiteral("panel.source"), QStringLiteral("射线源"),
        source_, {DockLocation::Right, QStringLiteral("device"), 388, 220});
    registered_ &= context.addPanel(QStringLiteral("panel.detector"), QStringLiteral("探测器"),
        detector_, {DockLocation::Right, QStringLiteral("device"), 388, 220});
    registered_ &= context.addPanel(QStringLiteral("panel.motion"), QStringLiteral("运动控制"),
        motion_, {DockLocation::Right, QStringLiteral("device"), 388, 240});
    registered_ &= context.addPanel(QStringLiteral("panel.scan"), QStringLiteral("采集配方"),
        scan_, {DockLocation::Right, QStringLiteral("device"), 388, 240});

    for (const auto &item : {std::pair{QStringLiteral("panel.source"), QStringLiteral("射线源")},
                             std::pair{QStringLiteral("panel.detector"), QStringLiteral("探测器")},
                             std::pair{QStringLiteral("panel.motion"), QStringLiteral("运动控制")},
                             std::pair{QStringLiteral("panel.scan"), QStringLiteral("采集配方")}}) {
        auto *toggle = action(shell_.window(), item.second, QStringLiteral("panel_right"));
        QObject::connect(toggle, &QAction::triggered, shell_.window(),
            [this, id = item.first]() {
                shell_.setPanelVisible(id, !shell_.isPanelVisible(id));
            });
        registered_ &= context.addCommand(QStringLiteral("ct.device.") + item.first,
            toggle, {QStringLiteral("设备"), QStringLiteral("停靠面板"),
                     CommandSize::Large, {}});
    }

    auto *refresh = action(shell_.window(), QStringLiteral("刷新面板"),
                           QStringLiteral("arrow_sync"), QKeySequence(QStringLiteral("F5")));
    QObject::connect(refresh, &QAction::triggered, shell_.window(), [this]() {
        if (source_) source_->refreshFromRuntime();
        if (detector_) detector_->refreshFromRuntime();
        if (motion_) motion_->refreshFromRuntime();
        if (scan_) scan_->refreshFromRuntime();
        refreshPanelsAndLiveStream();
        report(shell_, QStringLiteral("设备与联锁状态已同步刷新"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.device.refresh"), refresh,
        {QStringLiteral("设备"), QStringLiteral("停靠面板"), CommandSize::Small, {}});

    auto *startScan = action(shell_.window(), QStringLiteral("启动采集"),
                             QStringLiteral("play"), QKeySequence(QStringLiteral("F9")));
    QObject::connect(startScan, &QAction::triggered, shell_.window(), [this]() {
        if (!runtime_ || !scan_) return;
        std::string runId;
        const auto res = runtime_->acquisition().startRun(scan_->buildRecipeFromUi(), &runId);
        report(shell_,
               res.ok() ? QStringLiteral("已启动采集任务 %1").arg(QString::fromUtf8(runId.c_str()))
                        : QString::fromUtf8(res.error.message.c_str()),
               !res.ok());
        refreshPanelsAndLiveStream();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.start"), startScan,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Large, {}});

    auto *stopScan = action(shell_.window(), QStringLiteral("停止采集"),
                            QStringLiteral("stop"), QKeySequence(QStringLiteral("Shift+F9")));
    QObject::connect(stopScan, &QAction::triggered, shell_.window(), [this]() {
        if (!runtime_) return;
        const auto res = runtime_->acquisition().requestStopOrAbort("Ribbon stop command");
        report(shell_, res.ok() ? QStringLiteral("已发送安全停止请求")
                                : QString::fromUtf8(res.error.message.c_str()),
               !res.ok());
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.stop"), stopScan,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Large, {}});

    auto *beamOff = action(shell_.window(), QStringLiteral("紧急关束"),
                           QStringLiteral("dismiss"), QKeySequence(QStringLiteral("F12")));
    QObject::connect(beamOff, &QAction::triggered, shell_.window(), [this]() {
        triggerAsyncBeamOff();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.beamoff"), beamOff,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Small, {}});

    auto *roleToggle = action(shell_.window(), QStringLiteral("维护工程师权限"),
                              QStringLiteral("settings"));
    roleToggle->setCheckable(true);
    roleToggle->setChecked(false);
    QObject::connect(roleToggle, &QAction::toggled, shell_.window(), [this](bool maint) {
        if (!runtime_) return;
        const auto newRole =
            maint ? acq::UserRole::MaintenanceEngineer : acq::UserRole::Operator;
        runtime_->devices().setCurrentRole(newRole);
        runtime_->alarms().recordAudit(
            newRole, "RoleSwitch", "SYSTEM", {}, runtime_->devices().nextCommandId(),
            "setCurrentRole", maint ? "MaintenanceEngineer" : "Operator", true);
        if (safetyBanner_) safetyBanner_->refreshFromRuntime();
        report(shell_, maint ? QStringLiteral("已切换至维护工程师权限（已记录审计）")
                             : QStringLiteral("已切换回操作员权限（已记录审计）"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.role"), roleToggle,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Small, {}});

    shell_.setStatusFieldVisible(QStringLiteral("product"), false);
    shell_.addStatusPill(QStringLiteral("workflow"), true, true);
    shell_.addStatusPill(QStringLiteral("pair"), true, false);
    shell_.addStatusPill(QStringLiteral("interlock"), true, true);
    shell_.addStatusPill(QStringLiteral("runmode"), true, false);
    updateHardwareStatusPills(shell_, *runtime_);

    // #6: Module tracks and explicitly stops/deletes its own QTimer in ~DeviceModule()!
    pollTimer_ = new QTimer(shell_.window());
    pollTimer_->setInterval(400); // Idle cadence; auto-accelerates to 50 ms (20 Hz) during active acquisition
    QObject::connect(pollTimer_, &QTimer::timeout, shell_.window(), [this]() {
        refreshPanelsAndLiveStream();
    });
    pollTimer_->start();

    // Wake UI timer immediately when an acquisition starts/transitions on any thread
    auto aliveWake = alive_;
    runtime_->acquisition().setStateChangedCallback([this, aliveWake]() {
        if (!aliveWake->load(std::memory_order_acquire)) return;
        if (auto *app = QCoreApplication::instance()) {
            QMetaObject::invokeMethod(
                app,
                [this, aliveWake]() {
                    if (!aliveWake->load(std::memory_order_acquire)) return;
                    telemetryDivider_ = 0;
                    refreshPanelsAndLiveStream();
                },
                Qt::QueuedConnection);
        }
    });
}

LogModule::LogModule(workbench::WorkbenchShell &shell,
                     acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {}

LogModule::~LogModule() {
    if (pollTimer_) {
        pollTimer_->stop();
        pollTimer_->disconnect();
        delete pollTimer_;
    }
}

QString LogModule::moduleId() const { return QStringLiteral("ct.logs"); }
void LogModule::registerWith(workbench::WorkbenchContext &context) {
    log_ = new LogPanel;
    alarms_ = new AlarmPanel(runtime_);
    tasks_ = new TaskQueuePanel(runtime_);
    alarms_->onStatusFeedback = [this](const QString &msg, bool err) {
        report(shell_, msg, err);
    };
    registered_ &= context.addPanel(QStringLiteral("panel.log"), QStringLiteral("采集日志"),
        log_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.alarms"), QStringLiteral("设备告警"),
        alarms_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.tasks"), QStringLiteral("任务队列"),
        tasks_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    auto *clear = action(shell_.window(), QStringLiteral("清空日志视图"),
                         QStringLiteral("dismiss"));
    QObject::connect(clear, &QAction::triggered, shell_.window(),
        [this]() { if (log_) log_->clearLog(); });
    registered_ &= context.addCommand(QStringLiteral("ct.log.clear"), clear,
        {QStringLiteral("设备"), QStringLiteral("日志"), CommandSize::Small, {}});
    auto *folder = action(shell_.window(), QStringLiteral("打开日志目录"),
                          QStringLiteral("folder_open"));
    QObject::connect(folder, &QAction::triggered, shell_.window(), []() {
        const auto path = logging::logFilePath();
        if (!path.empty()) QDesktopServices::openUrl(QUrl::fromLocalFile(
            QString::fromStdWString(path.parent_path().wstring())));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.log.folder"), folder,
        {QStringLiteral("设备"), QStringLiteral("日志"), CommandSize::Small, {}});

    if (runtime_) {
        pollTimer_ = new QTimer(shell_.window());
        pollTimer_->setInterval(500);
        QObject::connect(pollTimer_, &QTimer::timeout, shell_.window(), [this]() {
            const int target = runtime_->acquisition().isRunningOrPaused() ? 250 : 500;
            if (pollTimer_ && pollTimer_->interval() != target) {
                pollTimer_->setInterval(target);
            }
            if (alarms_ && alarms_->isVisible()) alarms_->refreshFromRuntime();
            if (tasks_ && tasks_->isVisible()) tasks_->refreshFromRuntime();
        });
        pollTimer_->start();
    }
}

SettingsModule::SettingsModule(workbench::WorkbenchShell &shell,
                               acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {}

QString SettingsModule::moduleId() const { return QStringLiteral("ct.settings"); }
void SettingsModule::registerWith(workbench::WorkbenchContext &context) {
    auto *settings = action(shell_.window(), QStringLiteral("应用设置…"),
                            QStringLiteral("settings"), QKeySequence(QStringLiteral("Ctrl+,")));
    QObject::connect(settings, &QAction::triggered, shell_.window(), [this]() {
        SettingsDialog dialog(shell_.window(), runtime_, &shell_.commands());
        if (dialog.exec() != QDialog::Accepted) return;
        NotificationManager::instance().syncPreferences();
        const auto minLogLevel = static_cast<logging::Level>(
            AppSettings::instance().minimumLogLevel());
        for (auto *top : QApplication::topLevelWidgets()) {
            if (!top) continue;
            for (auto *panel : top->findChildren<LogPanel *>()) {
                panel->setMinimumLevel(minLogLevel);
            }
        }
        for (const auto &id : shell_.documentIds()) {
            if (auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id))) {
                image->applyDisplaySettings();
            }
        }
    });
    registered_ &= context.addCommand(QStringLiteral("ct.settings.open"), settings,
        {QStringLiteral("设置"), QStringLiteral("应用设置"), CommandSize::Large, {}});
    registered_ &= context.addSettingsPage(QStringLiteral("ct.settings.info"),
        QStringLiteral("CTStudio"), [](QWidget *parent) -> QWidget * {
            return new QLabel(QStringLiteral("CTStudio 图像与设备工作区设置"), parent);
        });
}

void applySavedShortcuts(workbench::CommandRegistry &registry) {
    const QString raw = AppSettings::instance().customShortcutsJson();
    if (raw.isEmpty()) return;
    const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8());
    if (!doc.isObject()) return;
    const QJsonObject obj = doc.object();

    const auto commands = registry.commands();
    QHash<QString, QKeySequence> desired;
    QSet<QString> customizedIds;
    for (const auto &cmd : commands) {
        if (!cmd.action) continue;
        desired.insert(cmd.id, cmd.shortcutLocked ? cmd.defaultShortcut : cmd.action->shortcut());
    }

    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
        if (!it.value().isString()) continue;
        const QString id = it.key();
        if (!desired.contains(id) || registry.isShortcutLocked(id)) continue;
        const QKeySequence seq = QKeySequence::fromString(it.value().toString(), QKeySequence::PortableText);
        if (!seq.isEmpty() && registry.isShortcutReserved(seq, id)) continue;
        desired.insert(id, seq);
        customizedIds.insert(id);
    }

    // Reject any customized shortcut that collides (exact or prefix) with another
    // command in the final desired mapping so tampered config never creates
    // ambiguous dead shortcuts.
    QHash<QString, QKeySequence> accepted;
    for (const auto &cmd : commands) {
        if (cmd.action && cmd.shortcutLocked) {
            accepted.insert(cmd.id, cmd.defaultShortcut);
        }
    }
    auto conflictsWithAccepted = [&](const QKeySequence &seq, const QString &selfId) {
        if (seq.isEmpty()) return false;
        for (auto it = accepted.constBegin(); it != accepted.constEnd(); ++it) {
            if (it.key() == selfId) continue;
            if (workbench::CommandRegistry::shortcutsConflict(it.value(), seq)) return true;
        }
        return false;
    };
    // First accept non-customized commands (using their current/default shortcuts)
    // unless a clean swap vacated them, then validate customized entries against
    // the whole desired set.
    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked) continue;
        const QKeySequence seq = desired.value(cmd.id);
        if (!customizedIds.contains(cmd.id)) {
            if (!conflictsWithAccepted(seq, cmd.id)) {
                accepted.insert(cmd.id, seq);
            } else {
                accepted.insert(cmd.id, QKeySequence());
            }
        }
    }
    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked || !customizedIds.contains(cmd.id)) continue;
        const QKeySequence seq = desired.value(cmd.id);
        if (!conflictsWithAccepted(seq, cmd.id)) {
            accepted.insert(cmd.id, seq);
        } else if (!conflictsWithAccepted(cmd.defaultShortcut, cmd.id)) {
            accepted.insert(cmd.id, cmd.defaultShortcut);
        } else {
            accepted.insert(cmd.id, QKeySequence());
        }
    }

    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked) continue;
        registry.setShortcut(cmd.id, accepted.value(cmd.id, cmd.defaultShortcut));
    }
}

} // namespace ct
