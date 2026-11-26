#include <workbench/CommandRegistry.h>
#include <workbench/DockFocusFrame.h>
#include <workbench/SettingsStore.h>
#include <workbench/Services.h>
#include <workbench/WorkbenchShell.h>
#include <DockAreaWidget.h>
#include <DockWidget.h>

#include <QAction>
#include <QApplication>
#include <QComboBox>
#include <QDialog>
#include <QFile>
#include <QJsonObject>
#include <QLabel>
#include <QStandardPaths>
#include <QTemporaryDir>
#include <QTimer>

#include <gtest/gtest.h>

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
    EXPECT_TRUE(shell.restoreLayout());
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
    EXPECT_TRUE(shell.closeDocument(QStringLiteral("first")));
    EXPECT_FALSE(shell.activateDocument(QStringLiteral("first")));
    EXPECT_FALSE(shell.documentIds().contains(QStringLiteral("first")));
    EXPECT_TRUE(shell.openDocument(QStringLiteral("sample.text"),
                                   QStringLiteral("first"), QStringLiteral("Reopened")));
    EXPECT_FALSE(shell.closeDocument(QStringLiteral("unknown")));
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
    EXPECT_FALSE(second.restoreLayout());
    EXPECT_TRUE(second.documentIds().isEmpty());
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

int main(int argc, char **argv) {
    QApplication application(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
