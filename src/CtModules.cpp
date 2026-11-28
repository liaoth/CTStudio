#include "CtModules.h"

#include "AppSettings.h"
#include "IconManager.h"
#include "ImageWindow.h"
#include "LogPanel.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "SettingsDialog.h"
#include "StatusPanels.h"
#include "TestImages.h"
#include "Theme.h"

#include <workbench/Services.h>
#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QApplication>
#include <QClipboard>
#include <QDesktopServices>
#include <QFileDialog>
#include <QFileInfo>
#include <QLabel>
#include <QMessageBox>
#include <QMenu>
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
} // namespace

ImageModule::ImageModule(workbench::WorkbenchShell &shell) : shell_(shell) {}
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
    report(shell_, QStringLiteral("已打开 %1").arg(title));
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

bool ImageModule::registerAction(workbench::WorkbenchContext &context,
        const QString &id, const QString &text, const QString &icon,
        const QKeySequence &shortcut, const CommandPlacement &placement,
        const std::function<void()> &callback, bool titleAction) {
    auto *created = action(shell_.window(), text, icon, shortcut);
    QObject::connect(created, &QAction::triggered, shell_.window(), callback);
    const bool ok = context.addCommand(id, created, placement);
    if (titleAction) context.addTitleAction(created);
    registered_ &= ok;
    return ok;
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
    context.observeDocuments(shell_.window(), [this, &context](
            workbench::DocumentEvent, const QString &) {
        QTimer::singleShot(0, shell_.window(), [this, &context]() {
            const auto id = shell_.activeDocumentId();
            auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id));
            context.setStatusField(QStringLiteral("active"), image
                ? QStringLiteral("活动图像：") + image->displayTitle()
                : QStringLiteral("活动图像：无"));
            context.setStatusField(QStringLiteral("count"),
                QStringLiteral("窗口：%1").arg(shell_.documentIds().size()));
        });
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

    registerAction(context, QStringLiteral("ct.image.new"), QStringLiteral("新建"),
        QStringLiteral("add"), QKeySequence(QStringLiteral("Ctrl+N")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Large, {}},
        [this]() { newImage(); }, true);
    registerAction(context, QStringLiteral("ct.image.open"), QStringLiteral("打开"),
        QStringLiteral("open"), QKeySequence(QStringLiteral("Ctrl+O")),
        {QStringLiteral("文件"), QStringLiteral("图像窗口"), CommandSize::Large, {}},
        [this]() {
            const auto paths = QFileDialog::getOpenFileNames(shell_.window(),
                QStringLiteral("打开图像"), AppSettings::instance().lastImageDirectory(),
                QStringLiteral("图像 (*.png *.bmp *.jpg *.jpeg *.tif *.tiff);;所有文件 (*.*)"),
                nullptr, QFileDialog::DontUseNativeDialog);
            for (const auto &path : paths) openFile(path);
        }, true);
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
}

QString DeviceModule::moduleId() const { return QStringLiteral("ct.devices"); }
void DeviceModule::registerWith(workbench::WorkbenchContext &context) {
    source_ = new DeviceStatusPanel(QStringLiteral("射线源"),
        QStringLiteral("X 射线源状态（只读）"),
        {QStringLiteral("状态"), QStringLiteral("电压"), QStringLiteral("电流")});
    detector_ = new DeviceStatusPanel(QStringLiteral("探测器"),
        QStringLiteral("探测器状态（只读）"),
        {QStringLiteral("状态"), QStringLiteral("分辨率"),
         QStringLiteral("帧率"), QStringLiteral("温度")});
    motion_ = new MotionStatusPanel;
    registered_ &= context.addPanel(QStringLiteral("panel.source"), QStringLiteral("射线源"),
        source_, {DockLocation::Right, QStringLiteral("device"), 336, 180});
    registered_ &= context.addPanel(QStringLiteral("panel.detector"), QStringLiteral("探测器"),
        detector_, {DockLocation::Right, QStringLiteral("device"), 336, 180});
    registered_ &= context.addPanel(QStringLiteral("panel.motion"), QStringLiteral("运动控制"),
        motion_, {DockLocation::Right, QStringLiteral("device"), 336, 220});
    for (const auto &item : {std::pair{QStringLiteral("panel.source"), QStringLiteral("射线源")},
                             std::pair{QStringLiteral("panel.detector"), QStringLiteral("探测器")},
                             std::pair{QStringLiteral("panel.motion"), QStringLiteral("运动控制")}}) {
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
        if (source_) source_->refresh();
        if (detector_) detector_->refresh();
        if (motion_) motion_->refresh();
        report(shell_, QStringLiteral("设备面板已刷新（演示·未接入）"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.device.refresh"), refresh,
        {QStringLiteral("设备"), QStringLiteral("停靠面板"), CommandSize::Small, {}});
}

QString LogModule::moduleId() const { return QStringLiteral("ct.logs"); }
void LogModule::registerWith(workbench::WorkbenchContext &context) {
    log_ = new LogPanel;
    auto *alarm = new AlarmPanel;
    auto *tasks = new TaskQueuePanel;
    registered_ &= context.addPanel(QStringLiteral("panel.log"), QStringLiteral("采集日志"),
        log_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.alarms"), QStringLiteral("设备告警"),
        alarm, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.tasks"), QStringLiteral("任务队列"),
        tasks, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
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
}

QString SettingsModule::moduleId() const { return QStringLiteral("ct.settings"); }
void SettingsModule::registerWith(workbench::WorkbenchContext &context) {
    auto *settings = action(shell_.window(), QStringLiteral("应用设置…"),
                            QStringLiteral("settings"), QKeySequence(QStringLiteral("Ctrl+,")));
    QObject::connect(settings, &QAction::triggered, shell_.window(), [this]() {
        SettingsDialog dialog(shell_.window());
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
