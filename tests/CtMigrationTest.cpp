#include "CtModules.h"
#include "AppSettings.h"
#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <QMenu>
#include <QTimer>
#include <QTemporaryDir>
#include <QJsonDocument>
#include <QJsonArray>
#include <QScopeGuard>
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

TEST(CtMigration, FailedRestoreKeepsLiveDocumentsAndFocus) {
    workbench::WorkbenchShell shell(info("restore-rollback"));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->show();
    images.openDemoImages();
    QApplication::processEvents();
    const auto ids = shell.documentIds();
    ASSERT_EQ(ids.size(), 4);
    const QString active = ids.at(1);
    ASSERT_TRUE(shell.activateDocument(active));
    auto *original = images.activeImage();
    ASSERT_NE(original, nullptr);
    auto view = original->canvas()->viewState();
    view.zoom = 1.75;
    original->canvas()->setViewState(view);
    ASSERT_TRUE(shell.setDocumentPinned(ids.first(), true));
    const auto size = shell.documentPaneSize(active);
    ASSERT_TRUE(shell.toggleDocumentFocus());
    ASSERT_TRUE(shell.saveLayout());
    QFile file(shell.layoutFilePath());
    ASSERT_TRUE(file.open(QIODevice::ReadOnly));
    const auto valid = QJsonDocument::fromJson(file.readAll()).object();
    file.close();
    int creations = 0;
    ASSERT_TRUE(shell.addDocumentType({"fails.second",
        [&](const QJsonObject &, QWidget *parent) -> QWidget * {
            return ++creations == 2 ? nullptr : new QLabel(parent);
        }, [](QWidget *) { return QJsonObject(); }}));
    for (const QString key : {"outer", "inner", "factory", "ads"}) {
        auto layout = valid;
        if (key == "factory") {
            auto entries = layout["documents"].toArray();
            for (int i = 0; i < entries.size(); ++i) {
                auto entry = entries.at(i).toObject();
                entry["type"] = "fails.second";
                entries[i] = entry;
            }
            layout["documents"] = entries;
        } else if (key == "ads") {
            // Well-formed XML reaches ADS but its incompatible version is rejected.
            auto xml = QByteArray::fromBase64(valid["inner"].toString().toLatin1());
            if (!xml.startsWith("<?xml")) xml = qUncompress(xml);
            ASSERT_TRUE(xml.contains("UserVersion=\"0\""));
            xml.replace("UserVersion=\"0\"", "UserVersion=\"9\"");
            layout["inner"] = QString::fromLatin1(xml.toBase64());
        } else {
            layout[key] = "%%%";
        }
        ASSERT_TRUE(file.open(QIODevice::WriteOnly | QIODevice::Truncate));
        file.write(QJsonDocument(layout).toJson());
        file.close();
        QString error;
        ASSERT_FALSE(shell.restoreLayout(&error)) << key.toStdString();
        EXPECT_FALSE(error.isEmpty());
        QApplication::processEvents();
        EXPECT_EQ(shell.documentIds(), ids);
        EXPECT_EQ(shell.activeDocumentId(), active);
        ASSERT_EQ(images.activeImage(), original);
        EXPECT_DOUBLE_EQ(original->canvas()->viewState().zoom, 1.75);
        EXPECT_TRUE(shell.isDocumentPinned(ids.first()));
        ASSERT_TRUE(shell.isDocumentFocused());
    }
    shell.toggleDocumentFocus();
    QApplication::processEvents();
    EXPECT_EQ(shell.documentPaneSize(active), size);
}

TEST(CtMigration, OpenWhileFocusedAndMissingSourceOnRestore) {
    workbench::WorkbenchShell shell(info("focused-open"));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->show();
    images.openDemoImages();
    QApplication::processEvents();
    QTemporaryDir dir;
    const auto path = dir.filePath("image.png");
    QImage bitmap(24, 16, QImage::Format_Grayscale8);
    bitmap.fill(Qt::white);
    ASSERT_TRUE(bitmap.save(path));
    for (int which = 0; which < 3; ++which) {
        ASSERT_TRUE(shell.toggleDocumentFocus());
        EXPECT_FALSE(images.openFile(dir.path()));
        EXPECT_TRUE(shell.isDocumentFocused());
        if (which == 0) ASSERT_FALSE(images.newImage().isEmpty());
        if (which == 1) ASSERT_TRUE(images.openSample(0));
        if (which == 2) ASSERT_TRUE(images.openFile(path));
        EXPECT_FALSE(shell.isDocumentFocused());
        EXPECT_EQ(shell.documentAreaCount(), 4);
        ASSERT_NE(images.activeImage(), nullptr);
    }
    const auto id = shell.activeDocumentId();
    ASSERT_TRUE(shell.saveLayout());
    ASSERT_TRUE(QFile::remove(path));
    ASSERT_TRUE(shell.restoreLayout());
    ASSERT_EQ(shell.activeDocumentId(), id);
    ASSERT_NE(images.activeImage(), nullptr);
    EXPECT_TRUE(images.activeImage()->hasError());
    EXPECT_EQ(images.activeImage()->sourcePath(), path);
}

TEST(CtMigration, CloseOthersUsesMenuTargetAndPreservesPins) {
    workbench::WorkbenchShell shell(info("close-others"));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->show();
    const auto a = images.newImage();
    const auto b = images.newImage();
    const auto pinned = images.newImage();
    ASSERT_TRUE(shell.setDocumentPinned(pinned, true));
    ASSERT_TRUE(shell.activateDocument(a));
    ads::CDockWidget *dock = nullptr;
    for (auto *widget : QApplication::allWidgets()) {
        auto *candidate = qobject_cast<ads::CDockWidget *>(widget);
        if (candidate && candidate->widget() == shell.documentWidget(b)) {
            dock = candidate;
            break;
        }
    }
    ASSERT_NE(dock, nullptr);
    QTimer::singleShot(0, shell.window(), [&] {
        auto *menu = qobject_cast<QMenu *>(QApplication::activePopupWidget());
        ASSERT_NE(menu, nullptr);
        for (auto *action : menu->actions())
            if (action->text() == QStringLiteral("关闭其他图像窗口")) action->trigger();
        menu->close();
    });
    emit dock->tabWidget()->customContextMenuRequested(QPoint(4, 4));
    EXPECT_EQ(shell.documentIds(), (QStringList{b, pinned}));
    const auto d = images.newImage();
    ASSERT_TRUE(shell.commands().execute("ct.image.close.others"));
    EXPECT_EQ(shell.documentIds(), (QStringList{pinned, d}));
}

TEST(CtMigration, DisabledNotificationsKeepFileAndLayoutErrorsVisible) {
    auto &settings = ct::AppSettings::instance();
    const bool previous = settings.notificationsEnabled();
    auto restore = qScopeGuard([&] { settings.setNotificationsEnabled(previous); });
    settings.setNotificationsEnabled(false);
    workbench::WorkbenchShell shell(info("quiet-errors"));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    EXPECT_FALSE(shell.notifications().isEnabled());
    auto *message = shell.window()->findChild<QLabel *>("WorkbenchStatus_message");
    ASSERT_NE(message, nullptr);
    EXPECT_FALSE(images.openFile("Z:/missing-ctstudio-12345.png"));
    EXPECT_TRUE(message->toolTip().contains("missing-ctstudio-12345.png"));
    EXPECT_FALSE(message->styleSheet().isEmpty());
    QFile::remove(shell.layoutFilePath());
    ASSERT_TRUE(shell.commands().execute("ct.workspace.restore"));
    EXPECT_TRUE(message->toolTip().contains(QStringLiteral("布局恢复失败")));
    EXPECT_FALSE(message->styleSheet().isEmpty());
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
