#include <workbench/CommandRegistry.h>
#include <workbench/CommandSearch.h>
#include <workbench/DockFocusFrame.h>
#include <workbench/DocumentHost.h>
#include <workbench/Logging.h>
#include <workbench/SettingsStore.h>
#include <workbench/Services.h>
#include <workbench/WorkbenchShell.h>
#include <DockAreaWidget.h>
#include <DockManager.h>
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <FloatingDockContainer.h>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QFile>
#include <QJsonObject>
#include <QKeyEvent>
#include <QLabel>
#include <QLineEdit>
#include <QMouseEvent>
#include <QStandardPaths>
#include <QTableWidget>
#include <QTemporaryDir>
#include <QTimer>
#include <QToolButton>
#include <QMenu>
#include <QProcess>
#include <QDir>
#include <QScopeGuard>

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <filesystem>
#include <future>
#include <thread>

namespace {
workbench::ApplicationInfo app(const QString &id) {
    return {QStringLiteral("tests"), id, id, QStringLiteral("1.0"),
            QStringLiteral("document")};
}

class TestModule final : public workbench::IWorkbenchModule {
public:
    QString moduleId() const override { return QStringLiteral("sample"); }
    void registerWith(workbench::WorkbenchContext &context) override {
        context.addDocumentType({QStringLiteral("sample.text"),
            [](const QJsonObject &state, QWidget *parent) -> QWidget * {
                return new QLabel(state.value(QStringLiteral("text")).toString(), parent);
            },
            [](QWidget *widget) {
                return QJsonObject{{QStringLiteral("text"),
                                    static_cast<QLabel *>(widget)->text()}};
            }});
        auto *action = new QAction(QStringLiteral("新建"));
        context.addCommand(QStringLiteral("sample.new"), action,
                           QStringLiteral("文件"), QStringLiteral("文档"));
        context.addPanel(QStringLiteral("sample.panel"), QStringLiteral("面板"),
                         new QLabel(QStringLiteral("工具")),
                         workbench::DockLocation::Right);
        context.addSettingsPage(QStringLiteral("sample.settings"),
            QStringLiteral("示例"), [](QWidget *parent) -> QWidget * {
                return new QLabel(QStringLiteral("设置"), parent);
            });
    }
};
} // namespace

TEST(WorkbenchKitTest, SettingsAreIsolatedByApplicationAndModule) {
    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    workbench::SettingsStore first(app(QStringLiteral("alpha")), directory.path());
    workbench::SettingsStore second(app(QStringLiteral("beta")), directory.path());
    first.setValue(QStringLiteral("editor"), QStringLiteral("density"), 2);
    first.setValue(QStringLiteral("viewer"), QStringLiteral("density"), 1);
    first.sync();
    EXPECT_EQ(first.value(QStringLiteral("editor"), QStringLiteral("density")).toInt(), 2);
    EXPECT_EQ(first.value(QStringLiteral("viewer"), QStringLiteral("density")).toInt(), 1);
    EXPECT_FALSE(second.value(QStringLiteral("editor"), QStringLiteral("density")).isValid());
    EXPECT_NE(first.filePath(), second.filePath());
}

TEST(WorkbenchKitTest, CommandsUseStableIdsAndGuardDestroyedActions) {
    workbench::CommandRegistry commands;
    QAction action(QStringLiteral("打开"));
    int triggers = 0;
    QObject::connect(&action, &QAction::triggered, [&]() { ++triggers; });
    EXPECT_TRUE(commands.registerAction(QStringLiteral("file.open"), &action,
                                        QStringLiteral("文件"), QStringLiteral("文档")));
    EXPECT_FALSE(commands.registerAction(QStringLiteral("file.open"), &action,
                                         QStringLiteral("文件"), QStringLiteral("文档")));
    EXPECT_TRUE(commands.execute(QStringLiteral("file.open")));
    EXPECT_EQ(triggers, 1);
    action.setEnabled(false);
    EXPECT_FALSE(commands.execute(QStringLiteral("file.open")));
    {
        QAction ephemeral(QStringLiteral("临时命令"));
        ASSERT_TRUE(commands.registerAction(QStringLiteral("file.temp"), &ephemeral,
                                            QStringLiteral("文件"), QStringLiteral("文档")));
    }
    EXPECT_FALSE(commands.execute(QStringLiteral("file.temp")));
    QAction replacement(QStringLiteral("替换"));
    EXPECT_FALSE(commands.registerAction(QStringLiteral("file.temp"), &replacement,
                                         QStringLiteral("文件"), QStringLiteral("文档")));
}

TEST(WorkbenchKitTest, AppearanceAndNotificationsAreConfigurable) {
    workbench::Appearance appearance;
    appearance.setAccent(QColor(QStringLiteral("#3566aa")));
    appearance.setThemeMode(workbench::ThemeMode::Dark);
    EXPECT_TRUE(appearance.isDark());
    EXPECT_EQ(appearance.accent(), QColor(QStringLiteral("#3566aa")));
    appearance.setThemeMode(workbench::ThemeMode::Light);
    EXPECT_FALSE(appearance.isDark());
    workbench::IconProvider icons;
    EXPECT_TRUE(icons.icon(QStringLiteral("missing.svg"), QSize(20, 20)).isNull());
    QTemporaryDir iconDirectory;
    ASSERT_TRUE(iconDirectory.isValid());
    QFile svg(iconDirectory.filePath(QStringLiteral("sample.svg")));
    ASSERT_TRUE(svg.open(QIODevice::WriteOnly));
    svg.write("<svg xmlns='http://www.w3.org/2000/svg' width='16' height='16'>"
              "<rect width='16' height='16' fill='currentColor'/></svg>");
    svg.close();
    icons.setRootDirectory(iconDirectory.path());
    const auto colored = icons.icon(QStringLiteral("sample.svg"), QSize(16, 16),
                                    QColor(QStringLiteral("#cd3456")));
    ASSERT_FALSE(colored.isNull());
    EXPECT_EQ(colored.pixmap(16, 16).toImage().pixelColor(8, 8),
              QColor(QStringLiteral("#cd3456")));
    EXPECT_TRUE(icons.icon(QStringLiteral("../sample.svg"), QSize(16, 16)).isNull());
    workbench::NotificationService notifications(QStringLiteral("test"));
    notifications.setEnabled(false);
    EXPECT_FALSE(notifications.warn(QStringLiteral("test"), QStringLiteral("warning")));
}

TEST(WorkbenchKitTest, ModuleDocumentsAndLayoutRestore) {
    workbench::WorkbenchShell shell(app(QStringLiteral("shelltest")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    EXPECT_FALSE(shell.registerModule(module));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("sample.1"),
                                   QStringLiteral("第一份"),
                                   {{QStringLiteral("text"), QStringLiteral("hello")}}));
    EXPECT_FALSE(shell.openDocument(QStringLiteral("sample.text"),
                                    QStringLiteral("sample.1"), QStringLiteral("duplicate")));
    EXPECT_TRUE(shell.setDocumentPinned(QStringLiteral("sample.1"), true));
    ASSERT_TRUE(shell.saveLayout());
    bool restored = false;
    shell.restoreLayout([&restored](bool ok, const QString &) { restored = ok; });
    EXPECT_TRUE(restored);
    EXPECT_EQ(shell.documentIds(), QStringList{QStringLiteral("sample.1")});
    EXPECT_TRUE(shell.isDocumentPinned(QStringLiteral("sample.1")));
    ads::CDockWidget *restoredDock = nullptr;
    for (auto *widget : QApplication::allWidgets()) {
        auto *dock = qobject_cast<ads::CDockWidget *>(widget);
        if (dock && dock->objectName() == QStringLiteral("sample.1"))
            restoredDock = dock;
    }
    ASSERT_NE(restoredDock, nullptr);
    ASSERT_NE(qobject_cast<QLabel *>(restoredDock->widget()), nullptr);
    EXPECT_EQ(static_cast<QLabel *>(restoredDock->widget())->text(),
              QStringLiteral("hello"));
    EXPECT_TRUE(shell.commands().execute(QStringLiteral("sample.new")));
}

TEST(WorkbenchKitTest, DocumentLifecycleAndSplit) {
    workbench::WorkbenchShell shell(app(QStringLiteral("lifecycle")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    shell.window()->resize(1000, 700);
    shell.window()->show();
    QApplication::processEvents();
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("first"), QStringLiteral("First")));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("second"), QStringLiteral("Second")));
    EXPECT_EQ(shell.documentIds().size(), 2);
    EXPECT_TRUE(shell.setDocumentPinned(QStringLiteral("second"), true));
    EXPECT_TRUE(shell.setDocumentPinned(QStringLiteral("first"), true));
    ads::CDockWidget *firstDock = nullptr;
    ads::CDockWidget *secondDock = nullptr;
    for (auto *widget : QApplication::allWidgets()) {
        auto *dock = qobject_cast<ads::CDockWidget *>(widget);
        if (dock && dock->objectName() == QStringLiteral("first")) {
            firstDock = dock;
        }
        if (dock && dock->objectName() == QStringLiteral("second"))
            secondDock = dock;
    }
    ASSERT_NE(firstDock, nullptr);
    ASSERT_NE(secondDock, nullptr);
    ASSERT_NE(firstDock->dockAreaWidget(), nullptr);
    EXPECT_EQ(firstDock->dockAreaWidget()->dockWidget(0)->objectName(),
              QStringLiteral("second"));
    EXPECT_EQ(firstDock->dockAreaWidget()->dockWidget(1)->objectName(),
              QStringLiteral("first"));
    EXPECT_EQ(shell.pinnedDocumentIds(),
              (QStringList{QStringLiteral("second"), QStringLiteral("first")}));
    EXPECT_FALSE(shell.setDocumentPinned(QStringLiteral("second"), false));
    EXPECT_EQ(firstDock->dockAreaWidget()->dockWidget(0)->objectName(),
              QStringLiteral("first"));
    auto *focus = shell.findChild<workbench::DockFocusFrame *>();
    ASSERT_NE(focus, nullptr);
    ASSERT_TRUE(shell.activateDocument(QStringLiteral("first")));
    EXPECT_EQ(focus->activeArea(), firstDock->dockAreaWidget());
    ASSERT_TRUE(shell.splitDocument(QStringLiteral("second"), Qt::Horizontal));
    QApplication::processEvents();
    EXPECT_LE(qAbs(firstDock->width() - secondDock->width()), 1);
    EXPECT_TRUE(shell.floatDocument(QStringLiteral("second")));
    EXPECT_TRUE(shell.dockDocument(QStringLiteral("second")));
    bool closedFirst = false;
    shell.closeDocument(QStringLiteral("first"), [&closedFirst](bool ok) { closedFirst = ok; });
    EXPECT_TRUE(closedFirst);
    EXPECT_FALSE(shell.activateDocument(QStringLiteral("first")));
    EXPECT_FALSE(shell.documentIds().contains(QStringLiteral("first")));
    EXPECT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("first"), QStringLiteral("Reopened")));
    bool closedUnknown = true;
    shell.closeDocument(QStringLiteral("unknown"), [&closedUnknown](bool ok) { closedUnknown = ok; });
    EXPECT_FALSE(closedUnknown);
}

TEST(WorkbenchKitTest, DifferentApplicationsDoNotShareLayout) {
    workbench::WorkbenchShell first(app(QStringLiteral("isolated-a")));
    workbench::WorkbenchShell second(app(QStringLiteral("isolated-b")));
    TestModule firstModule;
    TestModule secondModule;
    ASSERT_TRUE(first.registerModule(firstModule));
    ASSERT_TRUE(second.registerModule(secondModule));
    ASSERT_TRUE(first.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("only-a"), QStringLiteral("A")));
    ASSERT_TRUE(first.saveLayout());
    EXPECT_NE(first.layoutFilePath(), second.layoutFilePath());
    bool secondRestored = true;
    second.restoreLayout([&secondRestored](bool ok, const QString &) { secondRestored = ok; });
    EXPECT_FALSE(secondRestored);
    EXPECT_TRUE(second.documentIds().isEmpty());
}

TEST(WorkbenchKitTest, AsyncCloseGuardCoversSingleBatchFloatingReplaceAndReset) {
    workbench::WorkbenchShell shell(app(QStringLiteral("close-guard")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    shell.captureDefaultLayout();
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("doc.1"), QStringLiteral("Doc 1")));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("doc.2"), QStringLiteral("Doc 2")));
    ASSERT_TRUE(shell.saveLayout());

    bool allowClose = false;
    QStringList lastIds;
    workbench::DocumentCloseReason lastReason = workbench::DocumentCloseReason::SingleDocument;
    shell.setDocumentCloseGuard(
        [&](const workbench::DocumentCloseRequest &req, std::function<void(bool)> finish) {
            lastIds = req.documentIds;
            lastReason = req.reason;
            QTimer::singleShot(0, &shell, [finish = std::move(finish), &allowClose]() {
                finish(allowClose);
            });
        });

    // 1. Single close denied asynchronously
    bool done = false, result = true;
    shell.closeDocument(QStringLiteral("doc.1"), [&](bool ok) { done = true; result = ok; });
    while (!done) QApplication::processEvents();
    EXPECT_FALSE(result);
    EXPECT_EQ(lastReason, workbench::DocumentCloseReason::SingleDocument);
    EXPECT_EQ(shell.documentIds().size(), 2);

    // 2. ReplaceLayout denied asynchronously -> existing documents untouched!
    done = false; result = true;
    shell.restoreLayout([&](bool ok, const QString &) { done = true; result = ok; });
    while (!done) QApplication::processEvents();
    EXPECT_FALSE(result);
    EXPECT_EQ(lastReason, workbench::DocumentCloseReason::ReplaceLayout);
    EXPECT_EQ(lastIds.size(), 2);
    EXPECT_EQ(shell.documentIds().size(), 2);

    // 3. ResetLayout denied asynchronously -> existing documents untouched!
    done = false; result = true;
    shell.resetToDefaultLayout([&](bool ok) { done = true; result = ok; });
    while (!done) QApplication::processEvents();
    EXPECT_FALSE(result);
    EXPECT_EQ(lastReason, workbench::DocumentCloseReason::ResetLayout);
    EXPECT_EQ(shell.documentIds().size(), 2);

    // 4. Batch close approved asynchronously -> both documents destroyed!
    allowClose = true;
    done = false; result = false;
    shell.closeDocuments({QStringLiteral("doc.1"), QStringLiteral("doc.2")},
                         workbench::DocumentCloseReason::BatchDocuments,
                         [&](bool ok) { done = true; result = ok; });
    while (!done) QApplication::processEvents();
    EXPECT_TRUE(result);
    EXPECT_EQ(lastReason, workbench::DocumentCloseReason::BatchDocuments);
    EXPECT_TRUE(shell.documentIds().isEmpty());
}

TEST(WorkbenchKitTest, SettingsCancelRestoresAppearancePreview) {
    workbench::WorkbenchShell shell(app(QStringLiteral("settings-preview")));
    const auto previous = shell.appearance().themeMode();
    QTimer::singleShot(0, &shell, [&]() {
        auto *dialog = qobject_cast<QDialog *>(QApplication::activeModalWidget());
        if (!dialog) return;
        if (auto *theme = dialog->findChild<QComboBox *>())
            theme->setCurrentIndex(static_cast<int>(workbench::ThemeMode::Dark));
        dialog->reject();
    });
    shell.showSettings();
    EXPECT_EQ(shell.appearance().themeMode(), previous);
    EXPECT_EQ(shell.settings().value(QStringLiteral("shell"),
        QStringLiteral("theme")).toInt(), static_cast<int>(previous));
}

TEST(WorkbenchKitTest, CommandSearchMatchesAndExecutesAction) {
    workbench::CommandSearch search;
    QAction open(QStringLiteral("打开图像"), &search);
    open.setToolTip(QStringLiteral("选择本地图像文件"));
    open.setShortcut(QKeySequence(QStringLiteral("Ctrl+O")));
    QAction disabled(QStringLiteral("关闭图像"), &search);
    disabled.setEnabled(false);
    int executions = 0;
    QObject::connect(&open, &QAction::triggered, &search,
                     [&executions]() { ++executions; });
    search.addCommand(&open, QStringLiteral("文件"));
    search.addCommand(&disabled, QStringLiteral("图像"));
    EXPECT_TRUE(search.matches(QStringLiteral("本地"))
                    .contains(QStringLiteral("打开图像")));
    EXPECT_TRUE(search.matches(QStringLiteral("Ctrl+O"))
                    .contains(QStringLiteral("打开图像")));
    EXPECT_TRUE(search.matches(QStringLiteral("文件"))
                    .contains(QStringLiteral("打开图像")));
    search.setQuery(QStringLiteral("关闭"));
    EXPECT_FALSE(search.executeResult(0));
    search.setQuery(QStringLiteral("打开"));
    EXPECT_TRUE(search.executeResult(0));
    EXPECT_EQ(executions, 1);
}

TEST(WorkbenchKitTest, ToolAreaAndSelfDropCancelDocumentTabDrag) {
    workbench::WorkbenchShell shell(app(QStringLiteral("drop-guard")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    shell.window()->resize(1000, 700);
    shell.window()->show();
    QApplication::processEvents();
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("doc.1"), QStringLiteral("Doc 1")));
    QApplication::processEvents();

    ads::CDockWidget *docDock = nullptr;
    ads::CDockWidget *panelDock = nullptr;
    for (auto *widget : QApplication::allWidgets()) {
        auto *dock = qobject_cast<ads::CDockWidget *>(widget);
        if (!dock) continue;
        if (dock->objectName() == QStringLiteral("doc.1")) docDock = dock;
        if (dock->objectName() == QStringLiteral("sample.panel")) panelDock = dock;
    }
    ASSERT_NE(docDock, nullptr);
    ASSERT_NE(panelDock, nullptr);
    auto *tab = docDock->tabWidget();
    auto *originalArea = docDock->dockAreaWidget();
    auto *toolArea = panelDock->dockAreaWidget();
    ASSERT_NE(tab, nullptr);
    ASSERT_NE(originalArea, nullptr);
    ASSERT_NE(toolArea, nullptr);

    const QPoint tabCenter = tab->rect().center();
    const QPoint tabGlobal = tab->mapToGlobal(tabCenter);
    QMouseEvent press(QEvent::MouseButtonPress, tabCenter, tabGlobal,
                      Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &press);
    QMouseEvent move(QEvent::MouseMove, tabCenter + QPoint(0, 40),
                     tabGlobal + QPoint(0, 40), Qt::NoButton, Qt::LeftButton,
                     Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &move);
    QCoreApplication::processEvents();
    EXPECT_EQ(tab->dragState(), ads::DraggingFloatingWidget);

    const QPoint toolGlobal = toolArea->mapToGlobal(toolArea->rect().center());
    QMouseEvent releaseTool(QEvent::MouseButtonRelease,
                            tab->mapFromGlobal(toolGlobal), toolGlobal,
                            Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QCoreApplication::sendEvent(tab, &releaseTool);
    QCoreApplication::processEvents();

    EXPECT_EQ(tab->dragState(), ads::DraggingInactive);
    EXPECT_FALSE(docDock->isFloating());
    EXPECT_EQ(docDock->dockAreaWidget(), originalArea);
}

TEST(WorkbenchKitTest, MultiTabSplitSplitsOneToOne) {
    workbench::WorkbenchShell shell(app(QStringLiteral("multitab-split")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    shell.window()->resize(1200, 800);
    shell.window()->show();
    QApplication::processEvents();
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("tab.1"), QStringLiteral("Tab 1")));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("tab.2"), QStringLiteral("Tab 2")));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("tab.3"), QStringLiteral("Tab 3")));
    QApplication::processEvents();

    ads::CDockWidget *dock1 = nullptr;
    ads::CDockWidget *dock2 = nullptr;
    ads::CDockWidget *dock3 = nullptr;
    for (auto *widget : QApplication::allWidgets()) {
        auto *dock = qobject_cast<ads::CDockWidget *>(widget);
        if (!dock) continue;
        if (dock->objectName() == QStringLiteral("tab.1")) dock1 = dock;
        if (dock->objectName() == QStringLiteral("tab.2")) dock2 = dock;
        if (dock->objectName() == QStringLiteral("tab.3")) dock3 = dock;
    }
    ASSERT_TRUE(dock1 && dock2 && dock3);
    auto *area1 = dock1->dockAreaWidget();
    ASSERT_NE(area1, nullptr);
    auto *inner = dock1->dockManager();
    ASSERT_NE(inner, nullptr);

    // Simulate dragging an existing tab out of a multi-tab area onto its right edge
    // (triggers dockAreaCreated without emitting dockWidgetAdded).
    inner->addDockWidget(ads::RightDockWidgetArea, dock2, area1);
    QApplication::processEvents();
    EXPECT_LE(qAbs(shell.documentPaneSize(QStringLiteral("tab.1")).width() -
                   shell.documentPaneSize(QStringLiteral("tab.2")).width()), 2);

    // Split tab.3 vertically against area1 (tab.1) -> exact 1:1 vertical split.
    inner->addDockWidget(ads::BottomDockWidgetArea, dock3, area1);
    QApplication::processEvents();
    EXPECT_LE(qAbs(shell.documentPaneSize(QStringLiteral("tab.1")).height() -
                   shell.documentPaneSize(QStringLiteral("tab.3")).height()), 2);
}

TEST(WorkbenchKitTest, CommandRegistryLockAndConflictChecks) {
    workbench::CommandRegistry registry;
    QAction saveAct(QStringLiteral("保存布局"));
    saveAct.setShortcut(QKeySequence(QStringLiteral("Ctrl+S")));
    QAction openAct(QStringLiteral("打开"));
    openAct.setShortcut(QKeySequence(QStringLiteral("Ctrl+O")));
    QAction searchAct(QStringLiteral("命令搜索"));
    searchAct.setShortcut(QKeySequence(QStringLiteral("Ctrl+K")));

    ASSERT_TRUE(registry.registerAction(QStringLiteral("ws.save"), &saveAct,
                                        QStringLiteral("工作区"), QStringLiteral("布局")));
    ASSERT_TRUE(registry.registerAction(QStringLiteral("file.open"), &openAct,
                                        QStringLiteral("文件"), QStringLiteral("文件")));
    ASSERT_TRUE(registry.registerAction(QStringLiteral("ws.search"), &searchAct,
                                        QStringLiteral("工作区"), QStringLiteral("导航")));

    EXPECT_TRUE(workbench::CommandRegistry::shortcutsConflict(
        QKeySequence(QStringLiteral("Ctrl+K")), QKeySequence(QStringLiteral("Ctrl+K"))));
    EXPECT_TRUE(workbench::CommandRegistry::shortcutsConflict(
        QKeySequence(QStringLiteral("Ctrl+K")), QKeySequence(QStringLiteral("Ctrl+K, Ctrl+S"))));
    EXPECT_TRUE(workbench::CommandRegistry::shortcutsConflict(
        QKeySequence(QStringLiteral("Ctrl+K, Ctrl+S")), QKeySequence(QStringLiteral("Ctrl+K"))));
    EXPECT_FALSE(workbench::CommandRegistry::shortcutsConflict(
        QKeySequence(QStringLiteral("Ctrl+S")), QKeySequence(QStringLiteral("Ctrl+Shift+S"))));
    EXPECT_FALSE(workbench::CommandRegistry::shortcutsConflict(
        QKeySequence(), QKeySequence(QStringLiteral("Ctrl+S"))));

    ASSERT_TRUE(registry.setShortcutLocked(QStringLiteral("ws.save"), true));
    EXPECT_TRUE(registry.isShortcutLocked(QStringLiteral("ws.save")));
    EXPECT_FALSE(registry.setShortcut(QStringLiteral("ws.save"), QKeySequence()));
    EXPECT_FALSE(registry.setShortcut(QStringLiteral("ws.save"), QKeySequence(QStringLiteral("Ctrl+Alt+S"))));
    EXPECT_EQ(saveAct.shortcut(), QKeySequence(QStringLiteral("Ctrl+S")));

    EXPECT_TRUE(registry.isShortcutReserved(QKeySequence(QStringLiteral("Ctrl+S")), QStringLiteral("file.open")));
    EXPECT_TRUE(registry.isShortcutReserved(QKeySequence(QStringLiteral("Ctrl+S, Ctrl+A")), QStringLiteral("file.open")));
    EXPECT_FALSE(registry.setShortcut(QStringLiteral("file.open"), QKeySequence(QStringLiteral("Ctrl+S"))));
    EXPECT_FALSE(registry.setShortcut(QStringLiteral("file.open"), QKeySequence(QStringLiteral("Ctrl+S, Ctrl+A"))));
    EXPECT_EQ(openAct.shortcut(), QKeySequence(QStringLiteral("Ctrl+O")));

    EXPECT_TRUE(registry.setShortcut(QStringLiteral("file.open"), QKeySequence(QStringLiteral("Ctrl+Alt+O"))));
    EXPECT_EQ(openAct.shortcut(), QKeySequence(QStringLiteral("Ctrl+Alt+O")));
    registry.resetAllShortcuts();
    EXPECT_EQ(openAct.shortcut(), QKeySequence(QStringLiteral("Ctrl+O")));
    EXPECT_EQ(saveAct.shortcut(), QKeySequence(QStringLiteral("Ctrl+S")));
}

TEST(WorkbenchKitTest, ShellShortcutsWorkAcrossRibbonPagesAndFloatingWindows) {
    workbench::WorkbenchShell shell(app(QStringLiteral("shortcut-scope")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));

    int pageBCount = 0;
    int menuCount = 0;
    auto *pageBAct = new QAction(QStringLiteral("页面B命令"), shell.window());
    pageBAct->setShortcut(QKeySequence(QStringLiteral("Ctrl+Alt+B")));
    QObject::connect(pageBAct, &QAction::triggered, [&pageBCount]() { ++pageBCount; });
    ASSERT_TRUE(shell.addCommand(QStringLiteral("test.pageb"), pageBAct,
                                 {QStringLiteral("工具页"), QStringLiteral("操作"),
                                  workbench::CommandSize::Small, {}}));

    auto *menuAct = new QAction(QStringLiteral("菜单命令"), shell.window());
    menuAct->setShortcut(QKeySequence(QStringLiteral("F12")));
    QObject::connect(menuAct, &QAction::triggered, [&menuCount]() { ++menuCount; });
    ASSERT_TRUE(shell.addCommand(QStringLiteral("test.menu"), menuAct,
                                 {QStringLiteral("设备页"), QStringLiteral("急停"),
                                  workbench::CommandSize::MenuOnly, QStringLiteral("菜单")}));

    QMenu *parentMenu = nullptr;
    for (auto *menu : shell.window()->findChildren<QMenu *>())
        if (menu->actions().contains(menuAct)) parentMenu = menu;
    ASSERT_NE(parentMenu, nullptr);
    for (auto color : {Qt::blue, Qt::white, Qt::black}) {
        QPixmap sample(16, 16);
        sample.fill(color);
        menuAct->setIcon(QIcon(sample));
        EXPECT_EQ(parentMenu->menuAction()->icon().cacheKey(), menuAct->icon().cacheKey());
    }

    auto *floatContent = new QWidget;
    auto *floatEdit = new QLineEdit(floatContent);
    ASSERT_TRUE(shell.addPanel(QStringLiteral("test.float"), QStringLiteral("浮动工具"),
                               floatContent, {workbench::DockLocation::Right, {}, 0, 0, true, false}));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"), QStringLiteral("doc.s1"),
                                   QStringLiteral("Doc S1")));
    shell.window()->resize(1000, 700);
    shell.window()->show();
    QApplication::processEvents();

    // Verify shell registers command search (Ctrl+K) in CommandRegistry
    ASSERT_NE(shell.commands().action(QStringLiteral("workbench.command_search")), nullptr);
    EXPECT_EQ(shell.commands().action(QStringLiteral("workbench.command_search"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+K")));

    // Verify actions are attached to main window with WindowShortcut context
    EXPECT_TRUE(shell.window()->actions().contains(pageBAct));
    EXPECT_TRUE(shell.window()->actions().contains(menuAct));
    EXPECT_EQ(pageBAct->shortcutContext(), Qt::WindowShortcut);
    EXPECT_EQ(menuAct->shortcutContext(), Qt::WindowShortcut);

    // Open floating tool panel and float the document -> both floating windows must receive all actions
    ASSERT_TRUE(shell.showPanel(QStringLiteral("test.float"), true));
    ASSERT_TRUE(shell.floatDocument(QStringLiteral("doc.s1")));
    QApplication::processEvents();

    auto *toolFloat = qobject_cast<ads::CFloatingDockContainer *>(floatContent->window());
    auto *docFloat = qobject_cast<ads::CFloatingDockContainer *>(
        shell.documentWidget(QStringLiteral("doc.s1"))->window());
    ASSERT_NE(toolFloat, nullptr);
    ASSERT_NE(docFloat, nullptr);
    EXPECT_TRUE(toolFloat->actions().contains(pageBAct));
    EXPECT_TRUE(toolFloat->actions().contains(menuAct));
    EXPECT_TRUE(toolFloat->actions().contains(
        shell.commands().action(QStringLiteral("workbench.command_search"))));
    EXPECT_TRUE(docFloat->actions().contains(pageBAct));
    EXPECT_TRUE(docFloat->actions().contains(menuAct));
    EXPECT_TRUE(docFloat->actions().contains(
        shell.commands().action(QStringLiteral("workbench.command_search"))));

    // Disabled action must not execute
    menuAct->setEnabled(false);
    EXPECT_FALSE(shell.commands().execute(QStringLiteral("test.menu")));
    EXPECT_EQ(menuCount, 0);
    menuAct->setEnabled(true);
    EXPECT_TRUE(shell.commands().execute(QStringLiteral("test.menu")));
    EXPECT_EQ(menuCount, 1);

    // Focusing QLineEdit inside floating panel works cleanly without crash
    floatEdit->setFocus();
    QApplication::processEvents();
}

TEST(WorkbenchKitTest, RemediationCloseGuardLoggingAndSettingsConcurrency) {
    // --- P1-22(a): Guard self-replacement & abandoned finish callback never deadlocks ---
    {
        workbench::WorkbenchShell shell(app(QStringLiteral("p1-22-guard")));
        TestModule module;
        ASSERT_TRUE(shell.registerModule(module));
        ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                       QStringLiteral("doc.a"), QStringLiteral("Doc A")));

        // P1-22(b): resetToDefaultLayout without captureDefaultLayout() fails immediately WITHOUT invoking guard!
        int guardCalls = 0;
        shell.setDocumentCloseGuard([&](const workbench::DocumentCloseRequest &,
                                        std::function<void(bool)> finish) {
            ++guardCalls;
            finish(true);
        });
        bool resetDone = false;
        bool resetOk = true;
        shell.resetToDefaultLayout([&](bool ok) { resetDone = true; resetOk = ok; });
        EXPECT_TRUE(resetDone);
        EXPECT_FALSE(resetOk);
        EXPECT_EQ(guardCalls, 0);

        // Guard replaces itself AND deliberately drops `finish` without calling it!
        bool abandonedCallbackCalled = false;
        shell.setDocumentCloseGuard([&](const workbench::DocumentCloseRequest &,
                                        std::function<void(bool)> /*droppedFinish*/) {
            shell.setDocumentCloseGuard([](const workbench::DocumentCloseRequest &,
                                           std::function<void(bool)> f) {
                f(true);
            });
        });
        shell.requestClosePrecheck({QStringLiteral("doc.a")},
                                   workbench::DocumentCloseReason::SingleDocument,
                                   [&](bool proceed) { abandonedCallbackCalled = !proceed; });
        EXPECT_TRUE(abandonedCallbackCalled);

        // A subsequent close MUST NOT be deadlocked by stale closeGuardInFlight!
        bool secondClosed = false;
        shell.closeDocument(QStringLiteral("doc.a"), [&](bool ok) { secondClosed = ok; });
        EXPECT_TRUE(secondClosed);
        EXPECT_TRUE(shell.documentIds().isEmpty());
    }

    // --- P1-22(c): Closing a floated document container invokes FloatingWindow close guard ---
    {
        workbench::WorkbenchShell shell(app(QStringLiteral("p1-22-float")));
        TestModule module;
        ASSERT_TRUE(shell.registerModule(module));
        shell.window()->resize(1000, 700);
        shell.window()->show();
        QApplication::processEvents();
        ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                       QStringLiteral("doc.f1"), QStringLiteral("Float 1")));
        ASSERT_TRUE(shell.floatDocument(QStringLiteral("doc.f1")));
        QApplication::processEvents();

        auto *floating = qobject_cast<ads::CFloatingDockContainer *>(
            shell.documentWidget(QStringLiteral("doc.f1"))->window());
        ASSERT_NE(floating, nullptr);

        workbench::DocumentCloseReason seenReason = workbench::DocumentCloseReason::SingleDocument;
        bool allowFloatClose = false;
        shell.setDocumentCloseGuard([&](const workbench::DocumentCloseRequest &req,
                                        std::function<void(bool)> finish) {
            seenReason = req.reason;
            finish(allowFloatClose);
        });
        floating->close();
        QApplication::processEvents();
        EXPECT_EQ(seenReason, workbench::DocumentCloseReason::FloatingWindow);
        EXPECT_EQ(shell.documentIds(), QStringList{QStringLiteral("doc.f1")});

        allowFloatClose = true;
        floating->close();
        QApplication::processEvents();
        EXPECT_TRUE(shell.documentIds().isEmpty());
    }

    // --- P1-21: Synchronous Logging::removeSink waits for concurrent worker log calls ---
    {
        QTemporaryDir logDir;
        ASSERT_TRUE(logDir.isValid());
        workbench::logging::initialize(std::filesystem::path(logDir.path().toStdWString()),
                                       "wbkit-sync-sink-test", false);
        auto alive = std::make_shared<std::atomic<bool>>(true);
        std::atomic<int> uafHits{0};
        const auto sinkId = workbench::logging::addSink(
            [alive, &uafHits](const workbench::logging::Entry &) {
                if (!alive->load(std::memory_order_acquire)) {
                    ++uafHits;
                }
            });
        std::atomic<bool> stopLogging{false};
        std::thread writer([&]() {
            for (int i = 0; i < 200 && !stopLogging.load(); ++i) {
                workbench::logging::info("stress", "msg {}", i);
            }
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
        workbench::logging::removeSink(sinkId);
        alive->store(false, std::memory_order_release);
        stopLogging.store(true);
        writer.join();
        EXPECT_EQ(uafHits.load(), 0);

        // Second removeSink(id) must still wait when an earlier self-removal already
        // erased the sink from g_sinks while its callback is still executing.
        {
            std::promise<void> selfRemoved, teardownStarted;
            std::atomic<bool> release{false};
            std::atomic<bool> sinkAlive{true};
            std::atomic<int> sinkUafHits{0};
            std::atomic<std::size_t> idBox{0};
            std::atomic<bool> triggered{false};
            const std::size_t drainingId = workbench::logging::addSink(
                [&](const workbench::logging::Entry &entry) {
                    if (entry.category != "drain-test") return;
                    if (triggered.exchange(true, std::memory_order_acq_rel)) return;
                    workbench::logging::removeSink(idBox.load(std::memory_order_acquire));
                    selfRemoved.set_value();
                    while (!release.load(std::memory_order_acquire)) std::this_thread::yield();
                    if (!sinkAlive.load(std::memory_order_acquire)) ++sinkUafHits;
                });
            idBox.store(drainingId, std::memory_order_release);
            std::future<void> secondRemove;
            std::thread emitter([]() {
                workbench::logging::info("drain-test", "trigger self-remove");
            });
            const auto cleanup = qScopeGuard([&]() {
                release.store(true, std::memory_order_release);
                if (emitter.joinable()) emitter.join();
                if (secondRemove.valid()) secondRemove.wait();
            });
            ASSERT_EQ(selfRemoved.get_future().wait_for(std::chrono::seconds(2)),
                      std::future_status::ready);
            secondRemove = std::async(std::launch::async, [&]() {
                teardownStarted.set_value();
                workbench::logging::removeSink(drainingId);
                sinkAlive.store(false, std::memory_order_release);
            });
            teardownStarted.get_future().wait();
            EXPECT_EQ(secondRemove.wait_for(std::chrono::milliseconds(50)),
                      std::future_status::timeout)
                << "Second removeSink must wait for an in-flight sink that already self-removed";
            release.store(true, std::memory_order_release);
            emitter.join();
            ASSERT_EQ(secondRemove.wait_for(std::chrono::seconds(2)),
                      std::future_status::ready);
            secondRemove.get();
            EXPECT_EQ(sinkUafHits.load(), 0);
        }

        workbench::logging::shutdown();
    }

    // --- P2: Concurrent SettingsStore read/write safety ---
    {
        QTemporaryDir sdir;
        ASSERT_TRUE(sdir.isValid());
        workbench::SettingsStore store(app(QStringLiteral("concurrent-settings")), sdir.path());
        std::thread t1([&]() {
            for (int i = 0; i < 40; ++i) {
                store.setValue(QStringLiteral("m1"), QStringLiteral("k%1").arg(i % 5), i);
            }
        });
        std::thread t2([&]() {
            for (int i = 0; i < 40; ++i) {
                (void)store.value(QStringLiteral("m1"), QStringLiteral("k%1").arg(i % 5), -1);
            }
        });
        t1.join();
        t2.join();
        store.sync();
        EXPECT_FALSE(store.hasError());
    }
}

TEST(WorkbenchKitTest, TopBannerSlotMountsReplacesAndClearsWithoutBreakingLayout) {
    workbench::WorkbenchShell shell(app(QStringLiteral("top-banner")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));
    EXPECT_EQ(shell.topBannerWidget(), nullptr);

    shell.window()->resize(960, 640);
    shell.window()->show();
    QApplication::processEvents();

    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"), QStringLiteral("doc1"),
                                   QStringLiteral("Doc 1"),
                                   {{QStringLiteral("text"), QStringLiteral("hello")}}));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"), QStringLiteral("doc2"),
                                   QStringLiteral("Doc 2"),
                                   {{QStringLiteral("text"), QStringLiteral("world")}}));
    ASSERT_TRUE(shell.splitDocument(QStringLiteral("doc2"), Qt::Horizontal));
    EXPECT_EQ(shell.documentIds(), (QStringList{QStringLiteral("doc1"), QStringLiteral("doc2")}));

    auto *banner1 = new QLabel(QStringLiteral("Banner One"));
    banner1->setMinimumHeight(34);
    shell.setTopBannerWidget(banner1);
    QApplication::processEvents();
    EXPECT_EQ(shell.topBannerWidget(), banner1);
    EXPECT_TRUE(banner1->isVisible());
    EXPECT_GE(banner1->width(), 400);

    // Replacing banner schedules deletion of the old one and mounts the new one.
    auto *banner2 = new QLabel(QStringLiteral("Banner Two"));
    banner2->setMinimumHeight(38);
    shell.setTopBannerWidget(banner2);
    QApplication::processEvents();
    EXPECT_EQ(shell.topBannerWidget(), banner2);
    EXPECT_TRUE(banner2->isVisible());

    // Focus mode and document state remain intact with top banner mounted.
    EXPECT_TRUE(shell.toggleDocumentFocus());
    EXPECT_TRUE(shell.isDocumentFocused());
    EXPECT_EQ(shell.documentIds(), (QStringList{QStringLiteral("doc1"), QStringLiteral("doc2")}));
    EXPECT_FALSE(shell.toggleDocumentFocus());
    EXPECT_FALSE(shell.isDocumentFocused());

    // Clearing removes and hides the host slot cleanly.
    shell.setTopBannerWidget(nullptr);
    QApplication::processEvents();
    EXPECT_EQ(shell.topBannerWidget(), nullptr);
}

TEST(WorkbenchKitTest, UnicodeLogDirectoryWritesAndRotatesAtTheExpectedPath) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    const QString logDir = dir.filePath(QStringLiteral("中文日志/子目录"));
    QProcess child;
    child.start(QCoreApplication::applicationFilePath(),
                {QStringLiteral("--logging-path-child"), logDir});
    ASSERT_TRUE(child.waitForFinished(20000)) << child.errorString().toStdString();
    ASSERT_EQ(child.exitStatus(), QProcess::NormalExit) << child.readAllStandardError().toStdString();
    ASSERT_EQ(child.exitCode(), 0) << child.readAllStandardError().toStdString();
    QFile current(QDir(logDir).filePath(QStringLiteral("unicode.log")));
    QFile rotated(QDir(logDir).filePath(QStringLiteral("unicode.1.log")));
    ASSERT_TRUE(current.open(QIODevice::ReadOnly));
    ASSERT_TRUE(rotated.open(QIODevice::ReadOnly));
    EXPECT_TRUE(current.readAll().contains("unicode-path-regression"));
    EXPECT_TRUE(rotated.readAll().contains("unicode-path-regression"));
}

TEST(WorkbenchKitTest, LoggingCrossThreadDualSinkSelfAndCrossRemovalDoesNotDeadlock) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    workbench::logging::initialize(
        std::filesystem::path(dir.path().toStdWString()) / L"logs",
        "dual-sink-stress", false);
    const auto cleanup = qScopeGuard([]() { workbench::logging::shutdown(); });

    std::atomic<std::size_t> sinkAId{0};
    std::atomic<std::size_t> sinkBId{0};
    std::atomic<bool> startGate{false};
    std::atomic<bool> stopEmitters{false};
    std::atomic<bool> sinkAAlive{true};
    std::atomic<bool> sinkBAlive{true};
    std::atomic<int> uafHits{0};

    // Register two sinks: sink A removes sink B inside its callback;
    // sink B removes itself inside its callback; external thread also removes both.
    const std::size_t idA = workbench::logging::addSink([&](const workbench::logging::Entry &entry) {
        if (!sinkAAlive.load(std::memory_order_acquire)) ++uafHits;
        if (entry.category == "cross-remove") {
            const std::size_t target = sinkBId.load(std::memory_order_acquire);
            if (target != 0) workbench::logging::removeSink(target);
        }
    });
    const std::size_t idB = workbench::logging::addSink([&](const workbench::logging::Entry &entry) {
        if (!sinkBAlive.load(std::memory_order_acquire)) ++uafHits;
        if (entry.category == "self-remove") {
            const std::size_t self = sinkBId.load(std::memory_order_acquire);
            if (self != 0) workbench::logging::removeSink(self);
        }
    });
    sinkAId.store(idA, std::memory_order_release);
    sinkBId.store(idB, std::memory_order_release);

    std::future<void> worker1 = std::async(std::launch::async, [&]() {
        while (!startGate.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int i = 0; i < 150 && !stopEmitters.load(std::memory_order_acquire); ++i) {
            workbench::logging::info(i % 2 == 0 ? "cross-remove" : "self-remove", "w1 {}", i);
        }
    });
    std::future<void> worker2 = std::async(std::launch::async, [&]() {
        while (!startGate.load(std::memory_order_acquire)) std::this_thread::yield();
        for (int i = 0; i < 150 && !stopEmitters.load(std::memory_order_acquire); ++i) {
            workbench::logging::info(i % 2 == 0 ? "self-remove" : "cross-remove", "w2 {}", i);
        }
    });

    startGate.store(true, std::memory_order_release);
    std::this_thread::sleep_for(std::chrono::milliseconds(10));

    std::future<void> externalRemover = std::async(std::launch::async, [&]() {
        workbench::logging::removeSink(idB);
        sinkBAlive.store(false, std::memory_order_release);
        workbench::logging::removeSink(idA);
        sinkAAlive.store(false, std::memory_order_release);
    });

    ASSERT_EQ(externalRemover.wait_for(std::chrono::seconds(5)), std::future_status::ready)
        << "External removeSink timed out / deadlocked";
    stopEmitters.store(true, std::memory_order_release);
    ASSERT_EQ(worker1.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    ASSERT_EQ(worker2.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    externalRemover.get();
    worker1.get();
    worker2.get();
    EXPECT_EQ(uafHits.load(), 0);
}

TEST(WorkbenchKitTest, StablePageIdsAndTranslatorSwitch) {
    ASSERT_TRUE(workbench::installWorkbenchTranslator(*qApp, QStringLiteral("en_US")));
    auto restoreZh = qScopeGuard([]() {
        workbench::installWorkbenchTranslator(*qApp, QStringLiteral("zh_CN"));
    });

    workbench::WorkbenchShell enShell(app(QStringLiteral("wb-i18n-en")));
    auto *actEn = new QAction(QStringLiteral("Open"), enShell.window());
    ASSERT_TRUE(enShell.addCommand(QStringLiteral("wb.open"), actEn,
                                   {QStringLiteral("File"), QStringLiteral("Main"),
                                    workbench::CommandSize::Small, {}, QStringLiteral("page.file")}));
    EXPECT_TRUE(enShell.pageIds().contains(QStringLiteral("page.file")));
    EXPECT_TRUE(enShell.pageTitles().contains(QStringLiteral("Settings")));
    EXPECT_TRUE(enShell.setCurrentPageById(QStringLiteral("page.file")));

    ASSERT_TRUE(workbench::installWorkbenchTranslator(*qApp, QStringLiteral("zh_CN")));
    workbench::WorkbenchShell zhShell(app(QStringLiteral("wb-i18n-zh")));
    auto *actZh = new QAction(QStringLiteral("打开"), zhShell.window());
    ASSERT_TRUE(zhShell.addCommand(QStringLiteral("wb.open"), actZh,
                                   {QStringLiteral("文件"), QStringLiteral("主面板"),
                                    workbench::CommandSize::Small, {}, QStringLiteral("page.file")}));
    EXPECT_TRUE(zhShell.pageIds().contains(QStringLiteral("page.file")));
    EXPECT_TRUE(zhShell.pageTitles().contains(QStringLiteral("设置")));
    EXPECT_TRUE(zhShell.setCurrentPageById(QStringLiteral("page.file")));
}

TEST(WorkbenchKitTest, TitleBarRightWidgetAndPrewarmNonOverlap) {
    workbench::WorkbenchShell shell(app(QStringLiteral("titlebar-slot")));
    auto *prewarm = new QWidget;
    shell.installPrewarmWidget(prewarm);
    EXPECT_TRUE(prewarm->testAttribute(Qt::WA_TransparentForMouseEvents));
    EXPECT_EQ(prewarm->focusPolicy(), Qt::NoFocus);
    EXPECT_EQ(prewarm->size(), QSize(1, 1));

    auto *rightStrip = new QWidget;
    rightStrip->setMinimumWidth(260);
    rightStrip->setFixedHeight(32);
    shell.setTitleBarRightWidget(rightStrip);
    EXPECT_EQ(shell.titleBarRightWidget(), rightStrip);

    shell.window()->resize(1280, 720);
    shell.window()->show();
    QApplication::processEvents();
    EXPECT_TRUE(rightStrip->isVisible());
    EXPECT_GE(rightStrip->width(), 240);

    auto *searchEdit = shell.window()->findChild<QLineEdit *>(QStringLiteral("CommandSearch"));
    auto *searchBtn = shell.window()->findChild<QToolButton *>(QStringLiteral("TitleSearchButton"));
    ASSERT_NE(searchEdit, nullptr);
    ASSERT_NE(searchBtn, nullptr);
    if (searchEdit->isVisible()) {
        EXPECT_FALSE(searchEdit->geometry().intersects(rightStrip->geometry()));
    }
    if (searchBtn->isVisible()) {
        EXPECT_FALSE(searchBtn->geometry().intersects(rightStrip->geometry()));
    }

    shell.window()->resize(960, 600);
    QApplication::processEvents();
    if (searchEdit->isVisible()) {
        EXPECT_FALSE(searchEdit->geometry().intersects(rightStrip->geometry()));
    }
    if (searchBtn->isVisible()) {
        EXPECT_FALSE(searchBtn->geometry().intersects(rightStrip->geometry()));
    }

    shell.setTitleBarRightWidget(nullptr);
    QApplication::processEvents();
    EXPECT_EQ(shell.titleBarRightWidget(), nullptr);

    // Clear prewarm widget cleanly with nullptr
    QPointer<QWidget> prewarmGuard(prewarm);
    shell.installPrewarmWidget(nullptr);
    QCoreApplication::sendPostedEvents(nullptr, QEvent::DeferredDelete);
    QApplication::processEvents();
    EXPECT_TRUE(prewarmGuard.isNull());

    // Compact hysteresis prevents compactBanner oscillation when full width exceeds maxBannerW at >= 1120px
    struct CompactStrip final : public QWidget {
        int flips = 0;
        QSize sizeHint() const override {
            return property("compactBanner").toBool() ? QSize(240, 32) : QSize(1120, 32);
        }
        QSize minimumSizeHint() const override { return sizeHint(); }
        bool event(QEvent *ev) override {
            if (ev && ev->type() == QEvent::DynamicPropertyChange &&
                static_cast<QDynamicPropertyChangeEvent *>(ev)->propertyName() == "compactBanner") {
                ++flips;
                updateGeometry();
            }
            return QWidget::event(ev);
        }
    };
    auto *compactStrip = new CompactStrip;
    compactStrip->setFixedHeight(32);
    shell.window()->resize(1280, 720);
    shell.setTitleBarRightWidget(compactStrip);
    for (int i = 0; i < 6; ++i) {
        QApplication::processEvents();
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(compactStrip->property("compactBanner").toBool());
    EXPECT_LE(compactStrip->flips, 1);

    // Viewport mouse press on QAbstractItemView clears uiKeyboardFocus
    auto *table = new QTableWidget(2, 2);
    ASSERT_TRUE(shell.addPanel(QStringLiteral("test.table.focus"), QStringLiteral("Table"), table,
                               {workbench::DockLocation::Right, {}, 240, 180}));
    QApplication::processEvents();
    QFocusEvent tabFocusIn(QEvent::FocusIn, Qt::TabFocusReason);
    QApplication::sendEvent(table, &tabFocusIn);
    EXPECT_TRUE(table->property("uiKeyboardFocus").toBool());
    const QPoint vpPos = table->viewport()->rect().center();
    QMouseEvent vpPress(QEvent::MouseButtonPress, vpPos, table->viewport()->mapToGlobal(vpPos),
                        Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(table->viewport(), &vpPress);
    EXPECT_FALSE(table->property("uiKeyboardFocus").toBool());
}

TEST(WorkbenchKitTest, EmptyWorkspacePlaceholderFollowsDocumentLifecycle) {
    workbench::WorkbenchShell shell(app(QStringLiteral("empty-placeholder")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));

    auto *placeholder = new QLabel(QStringLiteral("Workspace Empty Placeholder"));
    shell.setEmptyWorkspaceWidget(placeholder);
    EXPECT_EQ(shell.emptyWorkspaceWidget(), placeholder);

    shell.window()->resize(1000, 680);
    shell.window()->show();
    QApplication::processEvents();

    auto *host = shell.window()->findChild<workbench::DocumentHost *>();
    ASSERT_NE(host, nullptr);
    EXPECT_TRUE(placeholder->isVisible());
    EXPECT_FALSE(host->addButton()->isVisible());
    EXPECT_EQ(placeholder->geometry(), host->rect());

    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("doc.1"), QStringLiteral("Doc 1")));
    QApplication::processEvents();
    EXPECT_FALSE(placeholder->isVisible());

    bool closed = false;
    shell.closeDocument(QStringLiteral("doc.1"), [&closed](bool ok) { closed = ok; });
    EXPECT_TRUE(closed);
    QApplication::processEvents();
    EXPECT_TRUE(placeholder->isVisible());
    EXPECT_FALSE(host->addButton()->isVisible());
}

TEST(WorkbenchKitTest, DragSoleDocumentTabFloatsAndToolDropCancelsWithoutEscLeak) {
    workbench::WorkbenchShell shell(app(QStringLiteral("sole-tab-drag-float")));
    TestModule module;
    ASSERT_TRUE(shell.registerModule(module));

    int escActionCalls = 0;
    auto *escAction = new QAction(QStringLiteral("Esc Pan Action"), shell.window());
    escAction->setShortcut(QKeySequence(Qt::Key_Escape));
    escAction->setShortcutContext(Qt::WindowShortcut);
    QObject::connect(escAction, &QAction::triggered, [&escActionCalls]() { ++escActionCalls; });
    shell.window()->addAction(escAction);

    auto *toolWidget = new QLabel(QStringLiteral("Outer Tool"));
    ASSERT_TRUE(shell.addPanel(QStringLiteral("test.outer_tool"), QStringLiteral("Outer Tool"),
                               toolWidget, {workbench::DockLocation::Right, {}, 260, 200}));
    ASSERT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("doc.sole"), QStringLiteral("Sole Doc")));
    shell.window()->resize(1200, 760);
    shell.window()->show();
    QApplication::processEvents();

    auto *host = shell.window()->findChild<workbench::DocumentHost *>();
    ASSERT_NE(host, nullptr);
    auto *docContent = shell.documentWidget(QStringLiteral("doc.sole"));
    ASSERT_NE(docContent, nullptr);
    auto *dock = host->dockManager()->findDockWidget(QStringLiteral("doc.sole"));
    ASSERT_NE(dock, nullptr);
    auto *tab = dock->tabWidget();
    ASSERT_NE(tab, nullptr);

    const QPoint origCursor = QCursor::pos();
    auto restoreCursor = qScopeGuard([origCursor]() { QCursor::setPos(origCursor); });

    // 1) Drag sole open tab downward inside its own central document area -> must float cleanly
    const QPoint pressLocal = tab->rect().center();
    const QPoint pressGlobal = tab->mapToGlobal(pressLocal);
    const QPoint floatGlobal = host->mapToGlobal(host->rect().center());
    QCursor::setPos(pressGlobal);
    QMouseEvent press1(QEvent::MouseButtonPress, pressLocal, pressGlobal,
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &press1);
    QApplication::processEvents();

    QCursor::setPos(floatGlobal);
    QMouseEvent move1(QEvent::MouseMove, tab->mapFromGlobal(floatGlobal), floatGlobal,
                      Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &move1);
    QApplication::processEvents();

    QMouseEvent release1(QEvent::MouseButtonRelease, tab->mapFromGlobal(floatGlobal), floatGlobal,
                         Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &release1);
    QApplication::processEvents();

    auto *floatingWin = qobject_cast<ads::CFloatingDockContainer *>(docContent->window());
    EXPECT_NE(floatingWin, nullptr);
    EXPECT_EQ(escActionCalls, 0);

    // 2) Re-dock and drag over outer tool panel -> must cancel without leaking Qt::Key_Escape
    ASSERT_TRUE(shell.dockDocument(QStringLiteral("doc.sole")));
    QApplication::processEvents();
    tab = dock->tabWidget();
    ASSERT_NE(tab, nullptr);

    const QPoint press2Global = tab->mapToGlobal(tab->rect().center());
    const QPoint toolGlobal = toolWidget->mapToGlobal(toolWidget->rect().center());
    QCursor::setPos(press2Global);
    QMouseEvent press2(QEvent::MouseButtonPress, tab->rect().center(), press2Global,
                       Qt::LeftButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &press2);
    QApplication::processEvents();

    QCursor::setPos(toolGlobal);
    QMouseEvent move2(QEvent::MouseMove, tab->mapFromGlobal(toolGlobal), toolGlobal,
                      Qt::NoButton, Qt::LeftButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &move2);
    QApplication::processEvents();

    QMouseEvent release2(QEvent::MouseButtonRelease, tab->mapFromGlobal(toolGlobal), toolGlobal,
                         Qt::LeftButton, Qt::NoButton, Qt::NoModifier);
    QApplication::sendEvent(tab, &release2);
    QApplication::processEvents();

    EXPECT_EQ(qobject_cast<ads::CFloatingDockContainer *>(docContent->window()), nullptr);
    EXPECT_EQ(escActionCalls, 0);
}

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    workbench::installWorkbenchTranslator(application, QStringLiteral("zh_CN"));
    const auto args = application.arguments();
    if (args.size() == 3 && args[1] == QStringLiteral("--logging-path-child")) {
        workbench::logging::initialize(std::filesystem::path(args[2].toStdWString()), "unicode", false);
        const std::string payload = "unicode-path-regression " + std::string(3500, 'x');
        for (int i = 0; i < 1700; ++i) workbench::logging::info("test", "{}", payload);
        workbench::logging::shutdown();
        return 0;
    }
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
