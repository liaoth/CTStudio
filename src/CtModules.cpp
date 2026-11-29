#include "CtModules.h"

#include "AppSettings.h"
#include "ui/components/FileExplorerPanel.h"
#include "ui/theme/IconManager.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/windows/ImageWindow.h"
#include "ui/components/LogPanel.h"
#include "Logging.h"
#include "NotificationManager.h"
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
#include <QTimer>
#include <QUrl>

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

QString formatProductStatus(acq::AcquisitionRuntime &rt) {
    const auto pair = QString::fromLatin1(acq::toString(rt.devices().activePair()));
    const auto sys = QString::fromLatin1(acq::toString(rt.devices().systemState()));
    // Pure read-only safety evaluation — zero side effects or COM blocking on GUI thread!
    const auto gate = rt.devices().evaluateRuntimeSafetyGate();
    const QString safetyText =
        gate.ok() ? QStringLiteral("联锁正常") : QStringLiteral("联锁阻断");
    const auto srcSnap = rt.devices().activeSource()
                             ? rt.devices().activeSource()->snapshot()
                             : acq::SourceSnapshot{};
    const QString modeBadge = srcSnap.identity.simulated
                                  ? QStringLiteral("SIM")
                                  : QStringLiteral("REAL");
    return QStringLiteral("%1 · %2 · %3 · [%4]")
        .arg(pair, sys, safetyText, modeBadge);
}
} // namespace

ImageModule::ImageModule(workbench::WorkbenchShell &shell) : shell_(shell) {}

ImageModule::~ImageModule() {
    if (filterDialog_) delete filterDialog_;
    if (metrologyDialog_) delete metrologyDialog_;
    if (measureListDialog_) delete measureListDialog_;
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
    if (!QFileInfo::exists(path)) {
        report(shell_, QStringLiteral("图像文件不存在：%1").arg(path), true);
        return false;
    }
    if (io::isRawBinaryPath(path)) {
        return openRawFile(path);
    }
    const auto id = nextId();
    const auto title = QFileInfo(path).completeBaseName();
    const QJsonObject source{{QStringLiteral("kind"), QStringLiteral("file")},
                             {QStringLiteral("path"), path},
                             {QStringLiteral("title"), title}};
    if (!shell_.openDocument(QStringLiteral("ct.image"), id, title,
                             {{QStringLiteral("id"), id},
                              {QStringLiteral("source"), source},
                              {QStringLiteral("requireImage"), true}})) {
        report(shell_, QStringLiteral("无法打开图像：%1").arg(path), true);
        return false;
    }
    AppSettings::instance().setLastImageDirectory(QFileInfo(path).absolutePath());
    AppSettings::instance().save();
    report(shell_, QStringLiteral("已打开 %1").arg(title));
    return true;
}

bool ImageModule::openRawFile(const QString &path) {
    if (!QFileInfo::exists(path)) {
        report(shell_, QStringLiteral("RAW 文件不存在：%1").arg(path), true);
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
FileExplorerPanel *ImageModule::fileExplorer() const { return fileExplorer_; }

void ImageModule::openFilterDialog(const QString &algorithmId) {
    if (!filterDialog_) {
        filterDialog_ = new FilterParameterDialog([this]() { return activeImage(); },
                                                  shell_.window());
        filterDialog_->onStatusFeedback = [this](const QString &msg, bool err) {
            report(shell_, msg, err);
        };
    }
    filterDialog_->openForAlgorithm(algorithmId);
    syncActiveImageUi();
}

void ImageModule::openMetrologySettingsDialog() {
    if (!metrologyDialog_) {
        metrologyDialog_ = new MetrologySettingsDialog([this]() { return activeImage(); },
                                                       shell_.window());
        metrologyDialog_->onStatusFeedback = [this](const QString &msg, bool err) {
            report(shell_, msg, err);
        };
    }
    metrologyDialog_->syncFromActiveWindow();
    metrologyDialog_->show();
    metrologyDialog_->raise();
    metrologyDialog_->activateWindow();
}

void ImageModule::openMeasurementListDialog() {
    if (!measureListDialog_) {
        measureListDialog_ = new MeasurementListDialog([this]() { return activeImage(); },
                                                       shell_.window());
        measureListDialog_->onStatusFeedback = [this](const QString &msg, bool err) {
            report(shell_, msg, err);
        };
    }
    measureListDialog_->refreshTable();
    measureListDialog_->show();
    measureListDialog_->raise();
    measureListDialog_->activateWindow();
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
    for (QAction *a : {undoAction_.data(), measureUndoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canUndo);
        a->setToolTip(undoTip);
    }
    for (QAction *a : {redoAction_.data(), measureRedoAction_.data()}) {
        if (!a) continue;
        a->setEnabled(canRedo);
        a->setToolTip(redoTip);
    }
    if (compareRawAction_) {
        compareRawAction_->setEnabled(img && img->canvas() &&
                                      img->canvas()->hasProcessedImage());
        const bool blocked = compareRawAction_->blockSignals(true);
        compareRawAction_->setChecked(img && img->isComparingRaw());
        compareRawAction_->blockSignals(blocked);
    }
    const ImageCanvas::ToolMode activeMode = activeToolMode_;
    for (auto it = toolActions_.cbegin(); it != toolActions_.cend(); ++it) {
        if (QAction *a = it.value()) {
            const bool blocked = a->blockSignals(true);
            a->setChecked(it.key() == static_cast<int>(activeMode));
            a->blockSignals(blocked);
        }
    }
    if (filterDialog_ && filterDialog_->isVisible()) {
        filterDialog_->syncActiveWindow();
    }
    if (metrologyDialog_ && metrologyDialog_->isVisible()) {
        metrologyDialog_->syncFromActiveWindow();
    }
    if (measureListDialog_ && measureListDialog_->isVisible()) {
        measureListDialog_->refreshTable();
    }
}

void ImageModule::closeOtherImages(const QString &keepId) {
    if (!shell_.documentWidget(keepId)) return;
    for (const auto &id : shell_.documentIds())
        if (id != keepId && !shell_.isDocumentPinned(id)) shell_.closeDocument(id);
}

void ImageModule::registerWith(workbench::WorkbenchContext &context) {
    NotificationManager::instance().bind(shell_.notifications());
    context.setStatusField(QStringLiteral("active"), QStringLiteral("活动图像：无"));
    context.setStatusField(QStringLiteral("count"), QStringLiteral("窗口：0"));
    const auto refreshDocumentStatus = [this, &context]() {
        const auto id = shell_.activeDocumentId();
        auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
        context.setStatusField(QStringLiteral("active"), image
            ? QStringLiteral("活动图像：") + image->displayTitle()
            : QStringLiteral("活动图像：无"));
        context.setStatusField(QStringLiteral("count"),
            QStringLiteral("窗口：%1").arg(shell_.documentIds().size()));
        syncActiveImageUi();
    };
    context.observeDocuments(shell_.window(), [this, refreshDocumentStatus](
            workbench::DocumentEvent, const QString &) {
        refreshDocumentStatus();
        QTimer::singleShot(0, shell_.window(), refreshDocumentStatus);
    });
    registered_ &= context.addDocumentType({
        QStringLiteral("ct.image"),
        [this](const QJsonObject &state, QWidget *parent) -> QWidget * {
            const auto id = state.value(QStringLiteral("id")).toString();
            auto *image = new ImageWindow(id, parent);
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
            image->onOpenAdditionalFiles = [this](const QStringList &paths) {
                for (const auto &p : paths) openFile(p);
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
            auto *save = menu->addAction(QStringLiteral("保存图像…"));
            save->setEnabled(image->hasImage());
            QObject::connect(save, &QAction::triggered, menu, [this, image]() {
                QString error;
                if (!image->saveImageAs(&error) && !error.isEmpty())
                    report(shell_, QStringLiteral("保存图像失败：%1").arg(error), true);
            });
            if (!image->sourcePath().isEmpty()) {
                auto *copy = menu->addAction(QStringLiteral("复制完整路径"));
                QObject::connect(copy, &QAction::triggered, menu, [this, image]() {
                    QApplication::clipboard()->setText(image->sourcePath());
                    if (QApplication::clipboard()->text() != image->sourcePath())
                        report(shell_, QStringLiteral("系统剪贴板不可用"), true);
                });
                auto *folder = menu->addAction(QStringLiteral("打开所在文件夹"));
                QObject::connect(folder, &QAction::triggered, menu, [image]() {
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
        }});

    fileExplorer_ = new FileExplorerPanel;
    fileExplorer_->onOpenImageRequested = [this](const QString &path) { openFile(path); };
    fileExplorer_->onOpenAsRawRequested = [this](const QString &path) { openRawFile(path); };
    registered_ &= context.addPanel(QStringLiteral("panel.files"), QStringLiteral("文件浏览"),
        fileExplorer_, {DockLocation::Left, QStringLiteral("explorer"), 248, 240});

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
    registerAction(context, QStringLiteral("ct.image.close"), QStringLiteral("关闭当前"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+W")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")},
        [this]() { shell_.closeDocument(shell_.activeDocumentId()); });
    registerAction(context, QStringLiteral("ct.image.close.all"), QStringLiteral("关闭全部"),
        QStringLiteral("dismiss"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")}, [this]() {
            const auto ids = shell_.documentIds();
            if (ids.size() > 1 && AppSettings::instance().confirmCloseMultipleImages() &&
                QMessageBox::question(shell_.window(), QStringLiteral("关闭图像"),
                    QStringLiteral("关闭全部 %1 个图像窗口？").arg(ids.size()))
                    != QMessageBox::Yes) return;
            for (const auto &id : ids)
                if (!shell_.isDocumentPinned(id)) shell_.closeDocument(id);
        });
    registerAction(context, QStringLiteral("ct.image.close.others"), QStringLiteral("关闭其他"),
        QStringLiteral("dismiss"), {},
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::MenuOnly,
         QStringLiteral("关闭图像")}, [this]() {
            closeOtherImages(shell_.activeDocumentId());
        });
    registerAction(context, QStringLiteral("ct.image.fit"), QStringLiteral("适应窗口"),
        QStringLiteral("resize_image"), {},
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Large, {}},
        [this]() { if (auto *image = activeImage()) image->canvas()->fitToWindow(); });
    registerAction(context, QStringLiteral("ct.image.actual"), QStringLiteral("原始比例"),
        QStringLiteral("full_screen_maximize"), {},
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Large, {}},
        [this]() { if (auto *image = activeImage()) image->canvas()->actualSize(); });
    registerAction(context, QStringLiteral("ct.image.focus"), QStringLiteral("专注当前图像"),
        QStringLiteral("arrow_maximize"), {},
        {QStringLiteral("图像"), QStringLiteral("视图"), CommandSize::Small, {}},
        [this]() { shell_.toggleDocumentFocus(); });

    // =========================================================================
    // Dedicated Top-Level Ribbon Page: 图像处理 (NO left dock panel!)
    // Dynamically populated from ImageFilterRegistry so future algorithms plug
    // right in with zero Ribbon boilerplate.
    // =========================================================================
    for (const auto &algo : proc::ImageFilterRegistry::instance().all()) {
        if (!algo) continue;
        const QString cmdId = QStringLiteral("ct.proc.") + algo->id();
        auto *algoAct = registerAction(
            context, cmdId, algo->displayName(), algo->iconName(), {},
            {QStringLiteral("图像处理"), algo->ribbonGroup(), CommandSize::Small, {}},
            [this, id = algo->id()]() { openFilterDialog(id); });
        if (algoAct) {
            algoAct->setToolTip(algo->displayName() + QStringLiteral(" — ") + algo->description());
        }
    }
    undoAction_ = registerAction(
        context, QStringLiteral("ct.proc.undo"), QStringLiteral("撤销"),
        QStringLiteral("arrow_undo"), QKeySequence::Undo,
        {QStringLiteral("图像处理"), QStringLiteral("历史与对比"), CommandSize::Large, {}},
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
        {QStringLiteral("图像处理"), QStringLiteral("历史与对比"), CommandSize::Large, {}},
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
        QStringLiteral("eye"), {},
        {QStringLiteral("图像处理"), QStringLiteral("历史与对比"), CommandSize::Small, {}},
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
        {QStringLiteral("图像处理"), QStringLiteral("历史与对比"), CommandSize::Small, {}},
        [this]() {
            if (auto *img = activeImage()) {
                img->resetToRawUndoable();
                report(shell_, QStringLiteral("已还原当前图像至原始像素（支持 Ctrl+Z 撤销）"));
                syncActiveImageUi();
            }
        });

    // =========================================================================
    // Dedicated Top-Level Ribbon Page: 测量工具 (NO left dock panel!)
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
             tool->kind() == proc::MeasurementKind::Angle)
                ? CommandSize::Large
                : CommandSize::Small;
        auto *toolAct = registerAction(
            context, QStringLiteral("ct.") + tool->id(), tool->displayName(),
            tool->iconName(), {},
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
        QStringLiteral("wrench"), {},
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Large, {}},
        [this]() { openMetrologySettingsDialog(); });
    registerAction(
        context, QStringLiteral("ct.measure.list"), QStringLiteral("测量列表"),
        QStringLiteral("document_table"), {},
        {QStringLiteral("测量工具"), QStringLiteral("标定与结果"), CommandSize::Large, {}},
        [this]() { openMeasurementListDialog(); });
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
    registerAction(context, QStringLiteral("ct.workspace.save"), QStringLiteral("保存布局"),
        QStringLiteral("save"), QKeySequence(QStringLiteral("Ctrl+S")),
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Large, {}},
        [this]() {
            QString error;
            const bool ok = shell_.saveLayout(&error);
            report(shell_, ok ? QStringLiteral("布局已保存")
                : QStringLiteral("布局保存失败：%1").arg(error), !ok);
        }, true);
    registerAction(context, QStringLiteral("ct.workspace.restore"), QStringLiteral("恢复布局"),
        QStringLiteral("arrow_undo"), QKeySequence(QStringLiteral("Ctrl+Shift+R")),
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Small, {}},
        [this]() {
            QString error;
            const bool ok = shell_.restoreLayout(&error);
            report(shell_, ok ? QStringLiteral("布局已恢复")
                : QStringLiteral("布局恢复失败：%1").arg(error), !ok);
        });
    registerAction(context, QStringLiteral("ct.workspace.reset"), QStringLiteral("恢复默认布局"),
        QStringLiteral("arrow_undo"), {},
        {QStringLiteral("工作区"), QStringLiteral("布局"), CommandSize::Small, {}},
        [this]() { shell_.resetToDefaultLayout(); });
    registerAction(context, QStringLiteral("ct.app.quit"), QStringLiteral("退出"),
        QStringLiteral("dismiss"), QKeySequence(QStringLiteral("Ctrl+Q")),
        {QStringLiteral("文件"), QStringLiteral("应用"), CommandSize::Small, {}},
        [this]() { shell_.window()->close(); });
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
}

QString DeviceModule::moduleId() const { return QStringLiteral("ct.devices"); }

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
        if (context) {
            context->setStatusField(QStringLiteral("product"), formatProductStatus(*runtime_));
        } else {
            shell_.setStatusField(QStringLiteral("product"), formatProductStatus(*runtime_));
        }
        if (source_ && source_->isVisible()) source_->refreshFromRuntime();
        if (detector_ && detector_->isVisible()) detector_->refreshFromRuntime();
        if (motion_ && motion_->isVisible()) motion_->refreshFromRuntime();
        if (scan_ && scan_->isVisible()) scan_->refreshFromRuntime();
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
            liveWindow->updateLiveStreamFrame(
                latest->width, latest->height, latest->pixels->data(),
                latest->validBits, liveTitle,
                QString::fromUtf8(latest->caption.c_str()));
        }
    }
}

void DeviceModule::registerWith(workbench::WorkbenchContext &context) {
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

        QPointer<QWidget> winGuard(shell_.window());
        acq::AcquisitionRuntime *rt = runtime_;
        switchWorker_ = std::thread([this, rt, target, winGuard]() {
            const auto res = rt->devices().requestSwitchPair(target, true);
            switchingInFlight_ = false;
            if (winGuard) {
                QMetaObject::invokeMethod(
                    winGuard,
                    [this, target, res]() {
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
        if (!runtime_) return;
        runtime_->acquisition().requestStopOrAbort("Operator emergency X-Ray OFF");
        const auto res = runtime_->devices().manualXRayOffAll();
        report(shell_, res.ok() ? QStringLiteral("双源 X-Ray 已全部关束确认")
                                : QString::fromUtf8(res.error.message.c_str()),
               !res.ok());
        refreshPanelsAndLiveStream();
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.beamoff"), beamOff,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Small, {}});

    auto *roleToggle = action(shell_.window(), QStringLiteral("维护工程师权限"),
                              QStringLiteral("settings"));
    roleToggle->setCheckable(true);
    roleToggle->setChecked(false);
    QObject::connect(roleToggle, &QAction::toggled, shell_.window(), [this](bool maint) {
        if (!runtime_) return;
        runtime_->devices().setCurrentRole(
            maint ? acq::UserRole::MaintenanceEngineer : acq::UserRole::Operator);
        report(shell_, maint ? QStringLiteral("已切换至维护工程师权限（已记录审计）")
                             : QStringLiteral("已切换回操作员权限"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.acq.role"), roleToggle,
        {QStringLiteral("设备"), QStringLiteral("采集与安全"), CommandSize::Small, {}});

    context.setStatusField(QStringLiteral("product"), formatProductStatus(*runtime_));

    // #6: Module tracks and explicitly stops/deletes its own QTimer in ~DeviceModule()!
    pollTimer_ = new QTimer(shell_.window());
    pollTimer_->setInterval(400); // Idle cadence; auto-accelerates to 50 ms (20 Hz) during active acquisition
    QObject::connect(pollTimer_, &QTimer::timeout, shell_.window(), [this]() {
        refreshPanelsAndLiveStream();
    });
    pollTimer_->start();

    // Wake UI timer immediately when an acquisition starts/transitions on any thread
    QPointer<QWidget> winWakeGuard(shell_.window());
    runtime_->acquisition().setStateChangedCallback([this, winWakeGuard]() {
        if (!winWakeGuard) return;
        QMetaObject::invokeMethod(
            winWakeGuard,
            [this]() {
                telemetryDivider_ = 0;
                refreshPanelsAndLiveStream();
            },
            Qt::QueuedConnection);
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
        SettingsDialog dialog(shell_.window(), runtime_);
        if (dialog.exec() != QDialog::Accepted) return;
        NotificationManager::instance().syncPreferences();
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

} // namespace ct
