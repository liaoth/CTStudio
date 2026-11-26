#include "CtModules.h"
#include "ImageWindow.h"

#include <workbench/CommandRegistry.h>
#include <workbench/Services.h>

#include <QApplication>
#include <QFile>
#include <QLabel>
#include <QLineEdit>
#include <QPixmap>
#include <QStatusBar>
#include <QToolBar>
#include <QToolButton>
#include <QStandardPaths>

#include <gtest/gtest.h>

namespace {
workbench::ApplicationInfo info(const QString &id) {
    return {QStringLiteral("ct-migration-tests"), id,
            QStringLiteral("CTStudio test"), QStringLiteral("1.0"), {},
            QStringLiteral("#8b7cf6")};
}

TEST(CtMigration, RegistersModulesAndExecutesSameAction) {
    workbench::WorkbenchShell shell(info(QStringLiteral("commands")));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell);
    ct::LogModule logs(shell);
    ct::SettingsModule settings(shell);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settings));
    EXPECT_FALSE(shell.registerModule(images));
    EXPECT_TRUE(images.registered());
    EXPECT_TRUE(devices.registered());
    EXPECT_TRUE(logs.registered());
    EXPECT_TRUE(settings.registered());
    EXPECT_EQ(shell.pageTitles(), (QStringList{QStringLiteral("文件"),
        QStringLiteral("图像"), QStringLiteral("工作区"),
        QStringLiteral("设备"), QStringLiteral("设置")}));
    auto *command = shell.commands().action(QStringLiteral("ct.image.sample.0"));
    ASSERT_NE(command, nullptr);
    EXPECT_TRUE(shell.commands().execute(QStringLiteral("ct.image.sample.0")));
    ASSERT_EQ(shell.documentIds().size(), 1);
    EXPECT_NE(dynamic_cast<ct::ImageWindow *>(
        shell.documentWidget(shell.activeDocumentId())), nullptr);
}

TEST(CtMigration, FourPanesFocusAndViewStateRestore) {
    workbench::WorkbenchShell shell(info(QStringLiteral("layout")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1400, 900);
    shell.window()->show();
    QApplication::processEvents();
    images.openDemoImages();
    QApplication::processEvents();
    ASSERT_EQ(shell.documentIds().size(), 4);
    ASSERT_EQ(shell.documentAreaCount(), 4);
    const QString first = QStringLiteral("image.1");
    const QString second = QStringLiteral("image.2");
    const QString third = QStringLiteral("image.3");
    const QString fourth = QStringLiteral("image.4");
    EXPECT_LE(qAbs(shell.documentPaneSize(first).width() -
                   shell.documentPaneSize(second).width()), 2);
    EXPECT_LE(qAbs(shell.documentPaneSize(first).height() -
                   shell.documentPaneSize(third).height()), 2);
    EXPECT_LE(qAbs(shell.documentPaneSize(second).height() -
                   shell.documentPaneSize(fourth).height()), 2);
    auto *image = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(second));
    ASSERT_NE(image, nullptr);
    auto view = image->canvas()->viewState();
    view.zoom = 1.5;
    image->canvas()->setViewState(view);
    ASSERT_TRUE(shell.setDocumentPinned(first, true));
    ASSERT_TRUE(shell.activateDocument(second));
    ASSERT_TRUE(shell.toggleDocumentFocus());
    EXPECT_TRUE(shell.isDocumentFocused());
    QString error;
    ASSERT_TRUE(shell.saveLayout(&error)) << error.toStdString();
    EXPECT_FALSE(shell.toggleDocumentFocus());
    EXPECT_FALSE(shell.isDocumentFocused());
    for (const auto &id : shell.documentIds())
        EXPECT_TRUE(shell.closeDocument(id));
    QApplication::processEvents();
    EXPECT_TRUE(shell.documentIds().isEmpty());
    ASSERT_TRUE(shell.restoreLayout(&error)) << error.toStdString();
    QApplication::processEvents();
    EXPECT_EQ(shell.documentIds().size(), 4);
    EXPECT_EQ(shell.documentAreaCount(), 4);
    EXPECT_TRUE(shell.isDocumentPinned(first));
    EXPECT_EQ(shell.activeDocumentId(), second);
    image = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(second));
    ASSERT_NE(image, nullptr);
    EXPECT_NEAR(image->canvas()->viewState().zoom, 1.5, 0.01);
    EXPECT_TRUE(image->hasImage());
}

TEST(CtMigration, MissingFileAndDamagedLayoutReportFailure) {
    workbench::WorkbenchShell shell(info(QStringLiteral("errors")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    EXPECT_FALSE(images.openFile(QStringLiteral("Z:/missing-ct-image-12345.png")));
    EXPECT_TRUE(shell.documentIds().isEmpty());
    QFile file(shell.layoutFilePath());
    ASSERT_TRUE(file.open(QIODevice::WriteOnly));
    file.write("{broken");
    file.close();
    QString error;
    EXPECT_FALSE(shell.restoreLayout(&error));
    EXPECT_FALSE(error.isEmpty());
}

TEST(CtMigration, PinnedImagesKeepOrderThroughFloatAndDock) {
    workbench::WorkbenchShell shell(info(QStringLiteral("pinned")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->show();
    ASSERT_TRUE(images.openSample(0));
    ASSERT_TRUE(images.openSample(1));
    ASSERT_TRUE(images.openSample(2));
    const auto first = QStringLiteral("image.1");
    const auto second = QStringLiteral("image.2");
    const auto third = QStringLiteral("image.3");
    ASSERT_TRUE(shell.setDocumentPinned(first, true));
    ASSERT_TRUE(shell.setDocumentPinned(second, true));
    EXPECT_EQ(shell.pinnedDocumentIds(), (QStringList{first, second}));
    ASSERT_TRUE(shell.floatDocument(third));
    QApplication::processEvents();
    ASSERT_TRUE(shell.dockDocument(third));
    QApplication::processEvents();
    EXPECT_EQ(shell.pinnedDocumentIds(), (QStringList{first, second}));
    EXPECT_EQ(shell.activeDocumentId(), third);
    EXPECT_FALSE(shell.setDocumentPinned(first, false));
    EXPECT_EQ(shell.pinnedDocumentIds(), (QStringList{second}));
}

TEST(CtMigration, CtModulesExposePanelsAndThemeChanges) {
    workbench::WorkbenchShell shell(info(QStringLiteral("panels")));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell);
    ct::LogModule logs(shell);
    ct::SettingsModule settings(shell);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settings));
    for (const auto &id : {"panel.source", "panel.detector", "panel.motion",
                           "panel.log", "panel.alarms", "panel.tasks"})
        EXPECT_TRUE(shell.isPanelVisible(QString::fromLatin1(id))) << id;
    shell.appearance().setThemeMode(workbench::ThemeMode::Light);
    EXPECT_FALSE(shell.appearance().isDark());
    shell.appearance().setThemeMode(workbench::ThemeMode::Dark);
    EXPECT_TRUE(shell.appearance().isDark());
    EXPECT_NE(shell.commands().action(QStringLiteral("ct.settings.open")), nullptr);
}

TEST(CtMigration, RestoresChromeAndPersistentStatus) {
    workbench::WorkbenchShell shell(info(QStringLiteral("chrome")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->show();
    QApplication::processEvents();
    auto *status = shell.window()->findChild<QStatusBar *>();
    ASSERT_NE(status, nullptr);
    EXPECT_TRUE(status->isVisible());
    EXPECT_EQ(status->height(), 34);
    auto *active = status->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_active"));
    auto *count = status->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_count"));
    auto *message = status->findChild<QLabel *>(QStringLiteral("WorkbenchStatus_message"));
    ASSERT_NE(active, nullptr);
    ASSERT_NE(count, nullptr);
    ASSERT_NE(message, nullptr);
    auto *quick = shell.window()->findChild<QToolBar *>(QStringLiteral("TitleQuickBar"));
    ASSERT_NE(quick, nullptr);
    EXPECT_GE(quick->actions().size(), 3);
    ASSERT_TRUE(images.openSample(0));
    QApplication::processEvents();
    QPixmap outlinePixmap(14, 14);
    outlinePixmap.fill(Qt::red);
    QPixmap filledPixmap(14, 14);
    filledPixmap.fill(Qt::blue);
    const QIcon outline(outlinePixmap);
    const QIcon filled(filledPixmap);
    shell.setChromeIcons({{}, {}, {}, outline, filled});
    auto *pin = shell.window()->findChild<QToolButton *>(
        QStringLiteral("workbenchPinButton"));
    ASSERT_NE(pin, nullptr);
    EXPECT_EQ(pin->icon().cacheKey(), outline.cacheKey());
    ASSERT_TRUE(shell.setDocumentPinned(shell.activeDocumentId(), true));
    EXPECT_EQ(pin->icon().cacheKey(), filled.cacheKey());
    EXPECT_NE(active->text(), QStringLiteral("活动图像：无"));
    EXPECT_EQ(count->text(), QStringLiteral("窗口：1"));
    const QString firstId = shell.activeDocumentId();
    ASSERT_TRUE(images.openSample(1));
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("活动图像：图像 B"));
    EXPECT_EQ(count->text(), QStringLiteral("窗口：2"));
    ASSERT_TRUE(shell.activateDocument(firstId));
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("活动图像：图像 A"));
    ASSERT_TRUE(shell.closeDocument(firstId));
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("活动图像：图像 B"));
    EXPECT_EQ(count->text(), QStringLiteral("窗口：1"));
    shell.showStatusMessage(QStringLiteral("测试错误"), true, 0);
    EXPECT_EQ(message->text(), QStringLiteral("测试错误"));
    EXPECT_TRUE(message->styleSheet().contains(QStringLiteral("#d94b60")));
    QList<int> widths;
    for (auto *button : shell.window()->findChildren<QToolButton *>()) {
        if (button->objectName() == QStringLiteral("SAMinimizeWindowButton") ||
            button->objectName() == QStringLiteral("SAMaximizeWindowButton") ||
            button->objectName() == QStringLiteral("SACloseWindowButton"))
            widths.append(button->width());
    }
    ASSERT_EQ(widths.size(), 3);
    EXPECT_EQ(widths.at(0), widths.at(1));
    EXPECT_EQ(widths.at(1), widths.at(2));
    shell.window()->resize(900, 650);
    QApplication::processEvents();
    auto *search = shell.window()->findChild<QLineEdit *>(
        QStringLiteral("CommandSearch"));
    ASSERT_NE(search, nullptr);
    EXPECT_FALSE(search->isVisible());
    search->show();
    search->setFocus();
    QApplication::processEvents();
    EXPECT_TRUE(search->isVisible());
    quick->setFocusPolicy(Qt::StrongFocus);
    quick->setFocus();
    QApplication::processEvents();
    EXPECT_FALSE(search->isVisible());
}
} // namespace

int main(int argc, char **argv) {
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
