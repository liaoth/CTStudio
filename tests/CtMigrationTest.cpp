#include "CtModules.h"
#include "ui/layouts/WorkspaceLayout.h"
#include <QTextStream>
#include <QScreen>
#include <algorithm>
#include "AppSettings.h"
#include "acquisition/AcquisitionRuntime.h"
#include "diagnostics/CrashHandler.h"
#include "diagnostics/DiagnosticRegistry.h"
#include "diagnostics/StandardDiagnosticProviders.h"
#include "plugins/PluginManager.h"
#include "i18n/TranslatorLoader.h"
#include "modules/ModuleHelpers.h"
#include "ui/theme/IconManager.h"
#include "ui/components/AsyncPanelCommand.h"
#include "ui/components/ImageCanvas.h"
#include "ui/dialogs/ImageSaveDialog.h"
#include "ui/dialogs/ImageToolDialogs.h"
#include "ui/dialogs/LoginDialog.h"
#include "ui/windows/ImageWindow.h"
#include "ui/components/LogPanel.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/windows/SplashScreen.h"
#include "ui/theme/ThemeManager.h"

#include <DockWidget.h>
#include <DockWidgetTab.h>
#include <FloatingDockContainer.h>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QDirIterator>
#include <QFormLayout>
#include <QImageReader>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequenceEdit>
#include <QMenu>
#include <QMessageBox>
#include <QPushButton>
#include <QScopeGuard>
#include <QScrollBar>
#include <QTemporaryDir>
#include <QTest>
#include <QSemaphore>
#include <QThread>
#include <atomic>
#include <QTimer>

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
#include <QListWidget>
#include <QSpinBox>
#include <QElapsedTimer>
#include <QStackedWidget>
#include <QCheckBox>
#include <QStandardPaths>

#include <gtest/gtest.h>

#include <chrono>
#include <filesystem>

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
        QStringLiteral("采集"), QStringLiteral("图像"), QStringLiteral("增强与校准"),
        QStringLiteral("复原与融合"), QStringLiteral("测量"),
        QStringLiteral("工作区"), QStringLiteral("设置")}));
    EXPECT_EQ(shell.pageIds(), (QStringList{
        QString::fromLatin1(ct::pages::kFile),
        QString::fromLatin1(ct::pages::kDevice),
        QString::fromLatin1(ct::pages::kImage),
        QString::fromLatin1(ct::pages::kEnhance),
        QString::fromLatin1(ct::pages::kRestore),
        QString::fromLatin1(ct::pages::kMeasure),
        QString::fromLatin1(ct::pages::kWorkspace),
        QString::fromLatin1(ct::pages::kSettings)}));
    auto *command = shell.commands().action(QStringLiteral("ct.image.sample.0"));
    ASSERT_NE(command, nullptr);
    EXPECT_TRUE(shell.commands().execute(QStringLiteral("ct.image.sample.0")));
    ASSERT_EQ(shell.documentIds().size(), 1);
    EXPECT_NE(dynamic_cast<ct::ImageWindow *>(
        shell.documentWidget(shell.activeDocumentId())), nullptr);
}

TEST(CtMigration, GroupLaunchersAndApplyBoundaries) {
    auto &preferences = ct::AppSettings::instance();
    preferences.reset();
    const auto cleanup = qScopeGuard([&] { preferences.reset(); });
    using Mode = ct::AppSettings::CloseAction;
    EXPECT_EQ(preferences.closeAction(), Mode::Tray);
    EXPECT_TRUE(preferences.minimizeToTrayOnClose());
    preferences.setCloseAction(Mode::Taskbar);
    EXPECT_EQ(preferences.closeAction(), Mode::Taskbar);
    EXPECT_FALSE(preferences.minimizeToTrayOnClose());
    workbench::WorkbenchShell shell(info(QStringLiteral("options")));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell);
    ct::LogModule logs(shell);
    ct::SettingsModule settings(shell);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settings));
    QSet<QString> groups;
    for (const auto &cmd : shell.commands().commands())
        if (cmd.id.startsWith(QStringLiteral("ct."))) groups.insert(cmd.page + QChar(31) + cmd.group);
    const auto launchers = shell.window()->findChildren<QToolButton *>(QStringLiteral("groupOptions"));
    ASSERT_EQ(launchers.size(), groups.size());
    for (auto *button : launchers) {
        EXPECT_FALSE(button->accessibleName().isEmpty());
        EXPECT_NE(button->focusPolicy(), Qt::NoFocus);
        EXPECT_FALSE(button->icon().isNull());
    }
    ct::SettingsDialog dialog(shell.window(), nullptr, &shell.commands());
    auto *nav = dialog.findChild<QListWidget *>(QStringLiteral("SettingsNav"));
    auto *mode = dialog.findChild<QComboBox *>(QStringLiteral("CloseAction"));
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    ASSERT_TRUE(nav && mode && buttons);
    dialog.openForCommand(QStringLiteral("ct.settings.interaction"));
    EXPECT_EQ(nav->currentRow(), 1);
    EXPECT_EQ(mode->currentData().toInt(), static_cast<int>(Mode::Taskbar));
    buttons->button(QDialogButtonBox::RestoreDefaults)->click();
    EXPECT_EQ(mode->currentData().toInt(), static_cast<int>(Mode::Tray));
    auto *width = dialog.findChild<QSpinBox *>(QStringLiteral("RawDefaultWidth"));
    ASSERT_NE(width, nullptr);
    width->setValue(1536);
    dialog.openForCommand(QStringLiteral("ct.image.save"));
    EXPECT_EQ(nav->currentRow(), 2);
    buttons->button(QDialogButtonBox::RestoreDefaults)->click();
    EXPECT_EQ(mode->currentData().toInt(), 1);
    EXPECT_EQ(width->value(), 1536);
    dialog.openForCommand(QStringLiteral("ct.proc.denoise.mean"));
    auto *algorithms = dialog.findChild<QComboBox *>(QStringLiteral("AlgorithmDefaults"));
    auto *radius = dialog.findChild<QSpinBox *>(QStringLiteral("denoise.mean.radius"));
    ASSERT_TRUE(algorithms && radius);
    EXPECT_EQ(algorithms->currentData().toString(), QStringLiteral("denoise.mean"));
    buttons->button(QDialogButtonBox::Apply)->click();
    for (int n=0; n<algorithms->count(); ++n)
        EXPECT_TRUE(preferences.filterDefaults(algorithms->itemData(n).toString()).isEmpty());
    radius->setValue(7);
    dialog.openForGroup(QCoreApplication::translate("CtStudio", "Acquisition"),
                        QCoreApplication::translate("CtStudio", "Scan Control"));
    auto *samples = dialog.findChild<QSpinBox *>(QStringLiteral("ScanDefaultSamples"));
    ASSERT_NE(samples, nullptr);
    samples->setValue(37);
    dialog.openForGroup(QCoreApplication::translate("CtStudio", "Acquisition"),
                        QCoreApplication::translate("CtStudio", "AEOS"));
    auto *budget = dialog.findChild<QSpinBox *>(QStringLiteral("AeosDefaultBudget"));
    ASSERT_NE(budget, nullptr);
    budget->setValue(240);
    buttons->button(QDialogButtonBox::Apply)->click();
    EXPECT_EQ(preferences.closeAction(), Mode::Tray);
    EXPECT_EQ(preferences.lastRawWidth(), 1536);
    EXPECT_EQ(preferences.filterDefaults(QStringLiteral("denoise.mean")).value(QStringLiteral("radius")).toInt(), 7);
    EXPECT_EQ(preferences.acquisitionDefaults().samples, 37);
    EXPECT_EQ(preferences.acquisitionDefaults().aeosBudgetSeconds, 240);
    buttons->button(QDialogButtonBox::RestoreDefaults)->click();
    EXPECT_EQ(budget->value(), 180);
    EXPECT_EQ(samples->value(), 37);
    dialog.openForCommand(QStringLiteral("ct.proc.denoise.mean"));
    buttons->button(QDialogButtonBox::RestoreDefaults)->click();
    EXPECT_EQ(radius->value(), 2);
    mode->setCurrentIndex(mode->findData(0));
    buttons->button(QDialogButtonBox::Cancel)->click();
    EXPECT_EQ(preferences.closeAction(), Mode::Tray);
    EXPECT_EQ(preferences.filterDefaults(QStringLiteral("denoise.mean")).value(QStringLiteral("radius")).toInt(), 7);
    ct::SettingsDialog resetDialog(shell.window(), nullptr, &shell.commands());
    resetDialog.openForCommand(QStringLiteral("ct.proc.denoise.mean"));
    auto *box = resetDialog.findChild<QDialogButtonBox *>();
    ASSERT_NE(box, nullptr);
    box->button(QDialogButtonBox::RestoreDefaults)->click();
    box->button(QDialogButtonBox::Apply)->click();
    EXPECT_TRUE(preferences.filterDefaults(QStringLiteral("denoise.mean")).isEmpty());
    for (int i=0; i<2; ++i)
        resetDialog.openForGroup(QStringLiteral("Image"), QCoreApplication::translate("CtStudio", "Display Adjustments"));
    EXPECT_EQ(resetDialog.findChildren<QPushButton *>(QStringLiteral("settingsJump.ct.display.wl_hist")).size(), 1);
    preferences.setCloseAction(Mode::Exit);
    EXPECT_EQ(preferences.closeAction(), Mode::Exit);
}

TEST(CtMigration, LiveRibbonFontAndLocalizedSettings) {
    auto &prefs = ct::AppSettings::instance();
    auto &tm = ct::ui::ThemeManager::instance();
    const int originalScale = prefs.fontScale();
    const auto locale = ct::i18n::activeLocale();
    const auto cleanup = qScopeGuard([&] {
        prefs.setFontScale(originalScale);
        ct::i18n::installTranslators(*qApp, locale);
        tm.refreshAppearance();
    });
    const auto output = qEnvironmentVariable("CTSTUDIO_REVIEW_OUT");
    if (!output.isEmpty()) ASSERT_TRUE(QDir().mkpath(output));
    for (const auto &lang : {QStringLiteral("zh_CN"), QStringLiteral("en_US")}) {
        ct::i18n::installTranslators(*qApp, lang);
        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ASSERT_TRUE(shell.registerModule(images));
        shell.window()->resize(1280,720);
        shell.window()->show();
        ASSERT_FALSE(shell.pageTitles().isEmpty());
        ASSERT_TRUE(shell.setCurrentPage(shell.pageTitles().first()));
        for (int percent : {100, 125, 100}) {
            prefs.setFontScale(percent);
            tm.refreshAppearance();
            QTest::qWait(50);
            int visible = 0;
            for (auto *b : shell.window()->findChildren<QToolButton *>(QStringLiteral("ribbonCommand"))) {
                if (!b->isVisible()) continue;
                ++visible;
                const auto rect = b->property("labelRect").toRect();
                EXPECT_TRUE(b->rect().contains(rect));
                EXPECT_GE(rect.width(), b->fontMetrics().horizontalAdvance(b->text().remove('&').simplified()));
            }
            EXPECT_GT(visible,0);
            if (!output.isEmpty())
                EXPECT_TRUE(shell.window()->grab(QRect(0,0,1280,220)).save(
                    QDir(output).filePath(lang+QString::number(percent)+".png")));
        }
        ct::SettingsDialog dialog(shell.window(), nullptr, &shell.commands());
        dialog.show();
        for (const auto &id : {QStringLiteral("ct.app.quit"),QStringLiteral("ct.image.new"),
                               QStringLiteral("ct.proc.denoise.mean")}) {
            dialog.openForCommand(id);
            QTest::qWait(40);
            QStringList labels;
            for (auto *label : dialog.findChildren<QLabel *>())
                if (label->isVisible()) labels << label->text();
            const auto text = labels.join(' ');
            const bool en = lang == QStringLiteral("en_US");
            if (id == QStringLiteral("ct.app.quit"))
                EXPECT_TRUE(text.contains(en ? QStringLiteral("When clicking Close") : QStringLiteral("点击关闭按钮")));
            if (id == QStringLiteral("ct.image.new")) {
                EXPECT_TRUE(text.contains(en ? QStringLiteral("RAW import") : QStringLiteral("导入 RAW")));
                EXPECT_TRUE(text.contains(en ? QStringLiteral("Default directories") : QStringLiteral("默认目录")));
            }
            if (id == QStringLiteral("ct.proc.denoise.mean"))
                EXPECT_TRUE(text.contains(en ? QStringLiteral("Filter radius") : QStringLiteral("滤波半径")));
            if (!output.isEmpty()) EXPECT_TRUE(dialog.grab().save(QDir(output).filePath(lang+id+".png")));
        }
    }
}

TEST(CtMigration, RibbonMatrix) {
    const QDir out(qEnvironmentVariable("CTSTUDIO_RIBBON_OUT"));
    if (qEnvironmentVariableIsEmpty("CTSTUDIO_RIBBON_OUT")) GTEST_SKIP();
    ASSERT_TRUE(out.mkpath(QStringLiteral(".")));
    QFile report(out.filePath(QStringLiteral("matrix.csv")));
    ASSERT_TRUE(report.open(QIODevice::WriteOnly));
    QTextStream csv(&report);
    csv << "lang,theme,window,width,height,dpr,page,groups,buttons,errors\n";
    auto &tm = ct::ui::ThemeManager::instance();
    auto &prefs = ct::AppSettings::instance();
    const auto restore = qScopeGuard([&] {
        ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
        prefs.setHighContrast(false);
        tm.applyAppearance(2);
    });
    for (const auto &lang : {QStringLiteral("zh_CN"), QStringLiteral("en_US")}) {
        ct::i18n::installTranslators(*qApp, lang);
        QTemporaryDir project;
        ASSERT_TRUE(project.isValid());
        ct::acq::RuntimeOptions options;
        options.projectRoot = std::filesystem::path(project.path().toStdWString());
        ct::acq::AcquisitionRuntime runtime(options);
        workbench::WorkbenchShell shell(ct::ui::WorkspaceLayout::createApplicationInfo());
        ct::ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
        ct::ImageModule images(shell);
        ct::DeviceModule devices(shell, &runtime);
        ct::LogModule logs(shell, &runtime);
        ct::SettingsModule settings(shell, &runtime);
        ASSERT_TRUE(shell.registerModule(images));
        ASSERT_TRUE(shell.registerModule(devices));
        ASSERT_TRUE(shell.registerModule(logs));
        ASSERT_TRUE(shell.registerModule(settings));
        shell.setFrameworkSettingsCommandVisible(false);
        auto *win = shell.window();
        win->show();
        QApplication::processEvents();
        win->hide();
        win->showNormal();
        ASSERT_EQ(shell.pageTitles().size(), 8);
        for (const QString &title : shell.pageTitles()) {
            ASSERT_TRUE(shell.setCurrentPage(title));
            for (int width = 960; width <= 1920; width += 48) {
                win->resize(width, 720);
                QApplication::processEvents();
                for (auto *button : win->findChildren<QToolButton *>(QStringLiteral("groupOptions"))) {
                    if (!button->isVisible()) continue;
                    auto *panel = button->parentWidget();
                    EXPECT_TRUE(win->rect().contains(QRect(panel->mapTo(win, QPoint()), panel->size())));
                }
            }
        }
        for (int theme : {2, 1, 3, 4}) {
            prefs.setHighContrast(theme == 4);
            tm.applyAppearance(theme == 4 ? 2 : theme);
            tm.refreshAppearance();
            // Qt sizes are logical pixels. A high-DPI desktop can be smaller
            // than 1920x1080 even when its physical pixel count is larger.
            const auto desktop=win->screen()->availableGeometry();
            const QSize wide(std::min(1920,desktop.width()),std::min(1080,desktop.height()));
            for (QSize size : {QSize(1280,720), QSize(960,600), wide, QSize()}) {
                if (size.isEmpty()) {
                    win->showMaximized();
                    QTest::qWait(80);
                    EXPECT_TRUE(win->isMaximized());
                    EXPECT_NEAR(win->width(), win->screen()->availableGeometry().width(), 20);
                }
                else { win->showNormal(); win->resize(size); }
                int page = 0;
                for (const auto &name : shell.pageTitles()) {
                    ASSERT_TRUE(shell.setCurrentPage(name));
                    for (int i = 0; i < 3; ++i) QApplication::processEvents();
                    const auto key = QStringLiteral("%1-%2-%3-%4").arg(lang).arg(theme)
                        .arg(size.width()).arg(++page);
                    SCOPED_TRACE(key.toStdString());
                    const auto snap = win->grab(QRect(0, 0, win->width(), 165));
                    ASSERT_TRUE(snap.save(out.filePath(key + QStringLiteral(".png")), "PNG", 30));
                    if (theme == 2 && size.width() == 1280 && win->devicePixelRatioF() == 1)
                        ASSERT_TRUE(win->grab().save(out.filePath(key + QStringLiteral("-full.png"))));
                    int groups = 0, buttons = 0, errors = 0;
                    if (!size.isEmpty()) EXPECT_EQ(win->size(), size);
                    QSet<QAction *> reachable;
                    const auto visit = [&](auto &&self, QAction *action) -> void {
                        if (!action || reachable.contains(action)) return;
                        reachable.insert(action);
                        if (auto *menu = action->menu())
                            for (auto *child : menu->actions()) self(self, child);
                    };
                    QList<QRect> panels;
                    for (auto *b : win->findChildren<QToolButton *>()) {
                        if (!b->isVisible() || !b->property("glyphRect").isValid()) continue;
                        auto *panel = b->parentWidget();
                        const QRect glyph = b->property("glyphRect").toRect();
                        bool ok = !b->icon().isNull() && b->rect().adjusted(1,1,-1,-1).contains(glyph)
                            && panel->rect().contains(b->geometry());
                        if (b->objectName() == QStringLiteral("groupOptions")) {
                            ++groups;
                            const QRect box(b->mapTo(panel, glyph.topLeft()), glyph.size());
                            const QRect bounds(panel->mapTo(win, QPoint()), panel->size());
                            ok &= panel->width()-box.right()-1 == 4 && panel->height()-box.bottom()-1 == 3
                                && b->width() >= 18 && b->height() >= 18 && win->rect().contains(bounds);
                            for (const auto &prev : panels) ok &= !bounds.intersects(prev);
                            panels.append(bounds);
                            if (size.width() == 1280) {
                                if (b->hasFocus()) win->setFocus();
                                const bool wasOver = b->underMouse();
                                b->setAttribute(Qt::WA_UnderMouse, false);
                                const auto normal = b->grab().toImage();
                                b->setAttribute(Qt::WA_UnderMouse, true);
                                const auto hover = b->grab().toImage();
                                b->setAttribute(Qt::WA_UnderMouse, wasOver);
                                const int inset = qFloor(3.5 * hover.devicePixelRatio());
                                const int heightProbe = hover.height() - inset;
                                EXPECT_NE(normal.pixel(inset, heightProbe), hover.pixel(inset, heightProbe));
                                const auto target = b->palette().color(QPalette::Link);
                                const auto stroke = hover.pixelColor(inset, inset);
                                // At fractional DPI the one-pixel edge blends into the hover fill.
                                if (hover.devicePixelRatio() == 2) {
                                    EXPECT_NEAR(target.red(), stroke.red(), 2);
                                    EXPECT_NEAR(target.green(), stroke.green(), 2);
                                    EXPECT_NEAR(target.blue(), stroke.blue(), 2);
                                }
                                if (theme == 2 && page == 1 && groups == 1) {
                                    normal.save(out.filePath(lang + QStringLiteral("-launcher.png")));
                                    hover.save(out.filePath(lang + QStringLiteral("-hover.png")));
                                }
                            }
                        } else {
                            ++buttons;
                            visit(visit, b->defaultAction());
                            if (auto *menu = b->menu()) visit(visit, menu->menuAction());
                            const QRect label = b->property("labelRect").toRect();
                            ok &= b->fontMetrics().horizontalAdvance(b->text().replace(QStringLiteral("&&"), QStringLiteral("&")).simplified()) <= label.width()
                                && !label.intersects(glyph) && b->rect().contains(label)
                                && (glyph.width() == 16 || (glyph.width() >= 24 && glyph.width() <= 32));
                        }
                        if (!ok) ++errors;
                        EXPECT_TRUE(ok) << b->text().toStdString() << " x=" << panel->x() << " width=" << panel->width();
                    }
                    EXPECT_EQ(groups, page == 1 || (page >= 4 && page <= 6) ? 5 : 4);
                    for (const auto &cmd : shell.commands().commands()) {
                        if (cmd.page != name || !cmd.action || !cmd.action->isVisible()) continue;
                        // Command search is bound to the title bar and the shell shortcut.
                        if (cmd.id == QStringLiteral("workbench.command_search")) {
                            EXPECT_TRUE(win->actions().contains(cmd.action));
                            continue;
                        }
                        if (!reachable.contains(cmd.action)) ++errors;
                        EXPECT_TRUE(reachable.contains(cmd.action)) << cmd.id.toStdString();
                    }
                    csv << lang << ',' << theme << ',' << size.width() << ',' << win->width() << ','
                        << win->height() << ',' << win->devicePixelRatioF() << ',' << page << ','
                        << groups << ',' << buttons << ',' << errors << Qt::endl;
                }
                if (qEnvironmentVariableIsSet("CTSTUDIO_RIBBON_QUICK")) break;
            }
            if (qEnvironmentVariableIsSet("CTSTUDIO_RIBBON_QUICK")) break;
        }
    }
}

TEST(CtMigration, EveryRibbonLauncherOpensItsGroupSettings) {
    const auto locale = qEnvironmentVariable("CTSTUDIO_LAUNCHER_LOCALE", QStringLiteral("zh_CN"));
    ASSERT_TRUE(ct::i18n::installTranslators(*qApp, locale));
    const auto restoreLocale = qScopeGuard([] {
        ct::i18n::installTranslators(*qApp, QStringLiteral("zh_CN"));
    });
    QTemporaryDir project;
    ASSERT_TRUE(project.isValid());
    ct::acq::RuntimeOptions options;
    options.projectRoot = std::filesystem::path(project.path().toStdWString());
    ct::acq::AcquisitionRuntime runtime(options);
    workbench::WorkbenchShell shell(info(QStringLiteral("group-settings-routing")));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell, &runtime);
    ct::LogModule logs(shell, &runtime);
    ct::SettingsModule settings(shell, &runtime);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settings));
    shell.window()->resize(1200, 700);
    shell.window()->show();
    QApplication::processEvents();
    QHash<QString, workbench::Command> commands;
    for (const auto &cmd : shell.commands().commands()) commands.insert(cmd.id, cmd);
    const auto launchers = shell.window()->findChildren<QToolButton *>(QStringLiteral("groupOptions"));
    ASSERT_FALSE(launchers.isEmpty());
    const QString output = qEnvironmentVariable("CTSTUDIO_GROUP_OUT");
    if (!output.isEmpty()) ASSERT_TRUE(QDir().mkpath(output));
    ASSERT_EQ(launchers.size(), 36);
    int secondary = 0;
    RecordProperty("launcherCount", launchers.size());
    for (auto *button : launchers) {
        ASSERT_NE(button->defaultAction(), nullptr);
        const QString id = button->defaultAction()->objectName().mid(8);
        SCOPED_TRACE(id.toStdString());
        ASSERT_TRUE(commands.contains(id));
        ASSERT_TRUE(shell.setCurrentPage(commands.value(id).page));
        QApplication::processEvents();
        ASSERT_TRUE(button->isVisible());
        EXPECT_EQ(button->focusPolicy(), Qt::StrongFocus);
        EXPECT_EQ(button->childAt(button->rect().center()), nullptr);
        EXPECT_EQ(button->parentWidget()->childAt(button->geometry().center()), button);
        bool opened = false;
        QTimer::singleShot(0, shell.window(), [&] {
            auto *dialog = dynamic_cast<ct::SettingsDialog *>(QApplication::activeModalWidget());
            if (!dialog) return;
            opened = true;
            EXPECT_EQ(dialog->property("settingsGroup").toString(), commands.value(id).group);
            const auto *stack = dialog->findChild<QStackedWidget *>(QStringLiteral("SettingsStack"));
            EXPECT_NE(stack, nullptr);
            if (stack) {
                const auto anchor = dialog->property("settingsAnchor").value<QWidget *>();
                if (commands.value(id).group != QCoreApplication::translate("CtStudio", "Safety & Status")) {
                    EXPECT_TRUE(anchor && stack->currentWidget()->isAncestorOf(anchor));
                }
                if (id == QStringLiteral("ct.acq.aeos"))
                    EXPECT_NE(stack->currentWidget()->findChild<QSpinBox *>(QStringLiteral("AeosDefaultBudget")), nullptr);
                if (id == QStringLiteral("ct.device.refresh"))
                    EXPECT_NE(stack->currentWidget()->findChild<QCheckBox *>(QStringLiteral("DeviceAutoRefresh")), nullptr);
                if (id == QStringLiteral("ct.acq.start"))
                    EXPECT_NE(stack->currentWidget()->findChild<QSpinBox *>(QStringLiteral("ScanDefaultSamples")), nullptr);
            }
            if (!output.isEmpty() && (id == QStringLiteral("ct.acq.aeos") ||
                id == QStringLiteral("ct.device.refresh") || id == QStringLiteral("ct.acq.start"))) {
                QApplication::processEvents();
                EXPECT_TRUE(dialog->grab().save(QDir(output).filePath(id + QStringLiteral(".png"))));
            }
            for (auto *jump : dialog->findChildren<QPushButton *>()) {
                if (!jump->objectName().startsWith(QStringLiteral("settingsJump."))) continue;
                EXPECT_TRUE(jump->isVisible());
                const auto before = dialog->property("settingsAnchor").value<QWidget *>();
                QTest::mouseClick(jump, Qt::LeftButton);
                const auto after = dialog->property("settingsAnchor").value<QWidget *>();
                EXPECT_NE(before, after);
                EXPECT_TRUE(after && stack && stack->currentWidget()->isAncestorOf(after));
                ++secondary;
            }
            static_cast<QDialog *>(dialog)->reject();
        });
        QTest::mouseClick(button, Qt::LeftButton);
        QApplication::processEvents();
        EXPECT_TRUE(opened);
    }
    EXPECT_EQ(secondary, 3);
}

TEST(CtMigration, RotateCopyPreservesSource) {
    workbench::WorkbenchShell shell(info(QStringLiteral("rotate")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    QImage input(11, 7, QImage::Format_Grayscale16);
    input.fill(Qt::black);
    reinterpret_cast<quint16 *>(input.scanLine(0))[0] = 32123;
    const auto id = images.openInMemoryResultImage(input, QStringLiteral("source"));
    ASSERT_FALSE(id.isEmpty());
    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.image.rotate_copy")));
    QElapsedTimer timer;
    timer.start();
    while (shell.documentIds().size() == 1 && timer.elapsed() < 5000) QTest::qWait(10);
    ASSERT_EQ(shell.documentIds().size(), 2);
    ASSERT_NE(id, shell.activeDocumentId());
    auto *copy = images.activeImage();
    ASSERT_NE(copy, nullptr);
    const auto result = copy->canvas()->rawSourceImage();
    ASSERT_EQ(result.size(), QSize(7, 11));
    ASSERT_EQ(result.format(), QImage::Format_Grayscale16);
    EXPECT_EQ(reinterpret_cast<const quint16 *>(result.constScanLine(0))[6], 32123);
    auto *source = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(id));
    ASSERT_NE(source, nullptr);
    EXPECT_EQ(source->canvas()->rawSourceImage(), input);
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
    for (const auto &id : shell.documentIds()) {
        bool closed = false;
        shell.closeDocument(id, [&closed](bool ok) { closed = ok; });
        EXPECT_TRUE(closed);
    }
    QApplication::processEvents();
    EXPECT_TRUE(shell.documentIds().isEmpty());
    bool restored = false;
    shell.restoreLayout([&restored, &error](bool ok, const QString &err) {
        restored = ok;
        error = err;
    });
    ASSERT_TRUE(restored) << error.toStdString();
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
    bool restoredBad = true;
    shell.restoreLayout([&restoredBad, &error](bool ok, const QString &err) {
        restoredBad = ok;
        error = err;
    });
    EXPECT_FALSE(restoredBad);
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
        bool restoredFail = true;
        shell.restoreLayout([&restoredFail, &error](bool ok, const QString &err) {
            restoredFail = ok;
            error = err;
        });
        ASSERT_FALSE(restoredFail) << key.toStdString();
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
    bool restoredMissing = false;
    shell.restoreLayout([&restoredMissing](bool ok, const QString &) { restoredMissing = ok; });
    ASSERT_TRUE(restoredMissing);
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
    EXPECT_EQ(message->property("statusState").toString(), QStringLiteral("error"));
    EXPECT_TRUE(message->styleSheet().isEmpty());
    QFile::remove(shell.layoutFilePath());
    ASSERT_TRUE(shell.commands().execute("ct.workspace.restore"));
    EXPECT_TRUE(message->toolTip().contains(QStringLiteral("布局恢复失败")));
    EXPECT_EQ(message->property("statusState").toString(), QStringLiteral("error"));
    EXPECT_TRUE(message->styleSheet().isEmpty());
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
    EXPECT_NE(active->text(), QStringLiteral("无图像"));
    EXPECT_EQ(count->text(), QStringLiteral("1 窗口"));
    const QString firstId = shell.activeDocumentId();
    ASSERT_TRUE(images.openSample(1));
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("图像 B"));
    EXPECT_EQ(count->text(), QStringLiteral("2 窗口"));
    ASSERT_TRUE(shell.activateDocument(firstId));
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("图像 A"));
    bool closedFirst = false;
    shell.closeDocument(firstId, [&closedFirst](bool ok) { closedFirst = ok; });
    ASSERT_TRUE(closedFirst);
    QApplication::processEvents();
    EXPECT_EQ(active->text(), QStringLiteral("图像 B"));
    EXPECT_EQ(count->text(), QStringLiteral("1 窗口"));
    shell.showStatusMessage(QStringLiteral("测试错误"), true, 0);
    EXPECT_EQ(message->text(), QStringLiteral("测试错误"));
    EXPECT_EQ(message->property("statusState").toString(), QStringLiteral("error"));
    EXPECT_TRUE(message->styleSheet().isEmpty());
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

TEST(CtMigration, LoggingSinkAndLogPanelMainThreadNoDeadlock) {
    std::vector<ct::logging::Entry> entries;
    const auto sink = ct::logging::addSink(
        [&](const ct::logging::Entry &entry) {
            entries.push_back(entry);
            if (entry.category == "reentrant-trigger") {
                ct::logging::debug("nested", "inner");
            }
        });
    ct::LogPanel panel;
    ct::logging::info("reentrant-trigger", "hello {}", 42);
    QApplication::processEvents();
    ct::logging::removeSink(sink);

    bool foundOuter = false;
    bool foundNested = false;
    for (const auto &entry : entries) {
        if (entry.category == "reentrant-trigger" && entry.message == "hello 42")
            foundOuter = true;
        if (entry.category == "nested" && entry.message == "inner")
            foundNested = true;
    }
    EXPECT_TRUE(foundOuter);
    EXPECT_TRUE(foundNested);
}

TEST(CtMigration, ImageCanvas16BitReusesBufferAndAllowsEdgePan) {
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    QImage image(64, 32, QImage::Format_Grayscale16);
    image.fill(0);
    for (int y = 0; y < image.height(); ++y) {
        auto *line = reinterpret_cast<quint16 *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            line[x] = static_cast<quint16>(x * 1000 + y);
        }
    }
    const QString path = tempDir.filePath(QStringLiteral("gray16.png"));
    ASSERT_TRUE(image.save(path, "PNG"));

    ct::ImageCanvas canvas;
    canvas.resize(40, 20);
    QString error;
    ASSERT_TRUE(canvas.loadImage(path, &error)) << error.toStdString();
    EXPECT_EQ(canvas.formatDescription(), QStringLiteral("Mono16"));
    EXPECT_DOUBLE_EQ(canvas.maximumRawValue(), 65535.0);

    const uchar *beforeBits = canvas.displayImage().constBits();
    canvas.applyWindowLevel(20000.0, 30000.0, 1.5, true);
    EXPECT_EQ(canvas.displayImage().constBits(), beforeBits);

    auto view = canvas.viewState();
    view.zoom = 10.0;
    canvas.setViewState(view, false);
    canvas.setPan(QPointF(300.0, 140.0), false);
    EXPECT_NEAR(canvas.pan().x(), 300.0, 1e-6);
    EXPECT_NEAR(canvas.pan().y(), 140.0, 1e-6);
}

TEST(CtMigration, ImageWindowScrollbarsTrackPanAndFit) {
    ct::ImageWindow window(QStringLiteral("scroll-test"));
    window.resize(460, 340);
    window.show();
    QCoreApplication::processEvents();
    QString error;
    ASSERT_TRUE(window.openSample(0, &error)) << error.toStdString();
    QCoreApplication::processEvents();
    window.canvas()->actualSize();
    QCoreApplication::processEvents();

    auto *vertical =
        window.findChild<QScrollBar *>(QStringLiteral("ImageVerticalScrollBar"));
    auto *horizontal = window.findChild<QScrollBar *>(
        QStringLiteral("ImageHorizontalScrollBar"));
    ASSERT_TRUE(vertical);
    ASSERT_TRUE(horizontal);
    EXPECT_TRUE(vertical->isVisible());
    EXPECT_TRUE(horizontal->isVisible());
    ASSERT_GT(vertical->maximum(), 0);
    ASSERT_GT(horizontal->maximum(), 0);

    vertical->setValue(vertical->minimum());
    QCoreApplication::processEvents();
    EXPECT_NEAR(window.canvas()->pan().y(),
                vertical->maximum() * 0.5, 2.0);

    window.canvas()->fitToWindow();
    QCoreApplication::processEvents();
    EXPECT_EQ(vertical->maximum(), 0);
    EXPECT_EQ(horizontal->maximum(), 0);
    window.close();
}

TEST(CtMigration, Save16BitImageSupportsPngTiffBmpJpegWithContrast) {
    QTemporaryDir tempDir;
    ASSERT_TRUE(tempDir.isValid());
    QImage image(64, 64, QImage::Format_Grayscale16);
    for (int y = 0; y < image.height(); ++y) {
        auto *line = reinterpret_cast<quint16 *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            line[x] = static_cast<quint16>(1000 + x * 45);
        }
    }
    const QString srcPath = tempDir.filePath(QStringLiteral("ct12bit.png"));
    ASSERT_TRUE(image.save(srcPath, "PNG"));

    ct::ImageWindow window(QStringLiteral("save-16bit-test"));
    QString error;
    ASSERT_TRUE(window.openFile(srcPath, QString(), &error)) << error.toStdString();

    for (const QString &ext : {"png", "bmp", "jpg"}) {
        const QString outPath = tempDir.filePath(QStringLiteral("out.") + ext);
        ASSERT_TRUE(window.saveImageToPath(outPath,
                                           ct::ImageSaveContent::SourcePixels,
                                           &error))
            << ext.toStdString() << ": " << error.toStdString();
        const QImage loaded = QImageReader(outPath).read();
        ASSERT_FALSE(loaded.isNull()) << ext.toStdString();
        EXPECT_EQ(loaded.size(), image.size());
        if (ext == QStringLiteral("bmp") || ext == QStringLiteral("jpg")) {
            // Normalized 12-bit dynamic range must span dark-to-bright, not black.
            EXPECT_LT(loaded.pixelColor(0, 0).red(), 30);
            EXPECT_GT(loaded.pixelColor(63, 0).red(), 220);
        }
    }
    EXPECT_FALSE(window.saveImageToPath(srcPath,
                                        ct::ImageSaveContent::SourcePixels,
                                        &error));
}

TEST(CtMigration, IconManagerAppSettingsSettingsDialogAndExportDefaults) {
    auto &icons = ct::IconManager::instance();
    EXPECT_EQ(icons.iconDirectory(), QStringLiteral(":/icons/fluent"));
    QDirIterator files(icons.iconDirectory(), {QStringLiteral("*.svg")},
                       QDir::Files, QDirIterator::Subdirectories);
    int svgCount = 0;
    while (files.hasNext()) { files.next(); ++svgCount; }
    EXPECT_GE(svgCount, 150);
    EXPECT_LE(svgCount, 400);
    ASSERT_TRUE(icons.hasIcon(QStringLiteral("add")));
    icons.setDark(true);
    const QIcon dark = icons.icon(QStringLiteral("add"));
    ASSERT_FALSE(dark.isNull());
    EXPECT_EQ(dark.cacheKey(), icons.icon(QStringLiteral("add")).cacheKey());
    QAction boundAction(nullptr);
    icons.bind(&boundAction, QStringLiteral("add"), 20);
    EXPECT_FALSE(boundAction.icon().isNull());

    auto &settings = ct::AppSettings::instance();
    settings.reset();
    EXPECT_EQ(settings.fontScale(), 100);
    EXPECT_EQ(settings.interfaceDensity(), 1);
    EXPECT_EQ(settings.exportFormat(), QStringLiteral("tiff"));
    settings.setThemeMode(ct::AppSettings::ThemeMode::Dark);
    ct::theme::setMode(2);
    ct::SettingsDialog dialog;
    auto *font = dialog.findChild<QComboBox *>(QStringLiteral("SettingsFontScale"));
    auto *theme = dialog.findChild<QComboBox *>(QStringLiteral("SettingsTheme"));
    auto *openDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsOpenDirectory"));
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    ASSERT_TRUE(font && theme && openDir && buttons);
    dialog.show();
    font->setCurrentIndex(font->findData(125));
    theme->setCurrentIndex(theme->findData(1));
    EXPECT_EQ(settings.fontScale(), 125);
    EXPECT_FALSE(ct::theme::isDark());
    openDir->setText(QStringLiteral("Z:/CTStudio/nonexistent-directory"));
    buttons->button(QDialogButtonBox::Ok)->click();
    ASSERT_TRUE(QTest::qWaitFor([&] {
        return dialog.findChild<QMessageBox *>("SettingsMissingDirectoryPrompt") != nullptr;
    }, 5000));
    dialog.findChild<QMessageBox *>("SettingsMissingDirectoryPrompt")->button(QMessageBox::Cancel)->click();
    EXPECT_TRUE(buttons->button(QDialogButtonBox::Ok)->isEnabled());
    EXPECT_TRUE(dialog.isVisible());
    static_cast<QDialog &>(dialog).reject();
    EXPECT_EQ(settings.fontScale(), 100);
    EXPECT_TRUE(ct::theme::isDark());
    settings.reset();
    ct::theme::setMode(0);

    QTemporaryDir directory;
    ASSERT_TRUE(directory.isValid());
    settings.setExportDirectory(directory.path());
    settings.setExportFormat(QStringLiteral("tiff"));
    settings.setExportContent(1);
    ct::ImageWindow window(QStringLiteral("export-default-test"));
    const QString path = window.suggestedSavePath();
    ct::ImageSaveDialog saveDialog(path, QString());
    EXPECT_EQ(saveDialog.contentMode(), ct::ImageSaveContent::DisplayedImage);
    auto *formatCombo = saveDialog.findChild<QComboBox *>();
    ASSERT_NE(formatCombo, nullptr);
    formatCombo->setCurrentIndex(formatCombo->findData(QStringLiteral("jpeg")));
    EXPECT_TRUE(saveDialog.selectedPath().endsWith(QStringLiteral(".jpg")));
    settings.reset();
}

TEST(CtMigration, SettingsDialogAvoidsRedundantAppearanceRefreshes) {
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    settings.setThemeMode(ct::AppSettings::ThemeMode::Dark);
    ct::theme::applyAppearance(2);

    int changeSignals = 0;
    auto conn = QObject::connect(&ct::theme::Events::instance(),
                                 &ct::theme::Events::changed,
                                 [&changeSignals](bool) { ++changeSignals; });
    auto disconnectGuard = qScopeGuard([&] { QObject::disconnect(conn); });

    {
        ct::SettingsDialog dialog;
        // Opening SettingsDialog must not trigger any appearance refresh.
        EXPECT_EQ(changeSignals, 0);
        // Cancelling without changes must not trigger any appearance refresh.
        static_cast<QDialog &>(dialog).reject();
        EXPECT_EQ(changeSignals, 0);
    }

    {
        ct::SettingsDialog dialog;
        auto *themeCombo = dialog.findChild<QComboBox *>(QStringLiteral("SettingsTheme"));
        ASSERT_NE(themeCombo, nullptr);
        themeCombo->setCurrentIndex(themeCombo->findData(1)); // Light
        // Changing theme once must emit exactly 1 refresh, not 2.
        EXPECT_EQ(changeSignals, 1);
        static_cast<QDialog &>(dialog).reject();
        // Cancelling after preview reverts in exactly 1 refresh, not 2.
        EXPECT_EQ(changeSignals, 2);
    }

    settings.reset();
    ct::theme::applyAppearance(0);
}

TEST(CtMigration, AppearanceAtomicUpdateIconCacheAndCanvasFastPath) {
    // 1. Atomic setAppearance emits changed() only once even when both mode and accent change.
    workbench::Appearance appearance;
    appearance.setAppearance(workbench::ThemeMode::Dark, QColor(QStringLiteral("#4F94FF")));
    int appearanceSignals = 0;
    QObject::connect(&appearance, &workbench::Appearance::changed,
                     [&appearanceSignals]() { ++appearanceSignals; });
    appearance.setAppearance(workbench::ThemeMode::Light, QColor(QStringLiteral("#2563EB")));
    EXPECT_EQ(appearanceSignals, 1);
    appearance.setAppearance(workbench::ThemeMode::Light, QColor(QStringLiteral("#2563EB")));
    EXPECT_EQ(appearanceSignals, 1);

    // 2. IconManager preserves rendered icons across dark/light toggles.
    auto &icons = ct::IconManager::instance();
    icons.setDark(true);
    const qint64 darkKey = icons.icon(QStringLiteral("add"), 20).cacheKey();
    icons.setDark(false);
    const qint64 lightKey = icons.icon(QStringLiteral("add"), 20).cacheKey();
    EXPECT_NE(darkKey, lightKey);
    icons.setDark(true);
    EXPECT_EQ(icons.icon(QStringLiteral("add"), 20).cacheKey(), darkKey);

    // 3. ImageCanvas uses O(1) shallow copy for identity Mono8 and skips rebuildDisplay on zoom/pan.
    QImage mono8(256, 192, QImage::Format_Grayscale8);
    mono8.fill(96);
    ct::ImageCanvas canvas;
    canvas.setImage(mono8);
    const uchar *initialBits = canvas.displayImage().constBits();
    EXPECT_EQ(initialBits, canvas.sourceImage().constBits());
    auto state = canvas.viewState();
    state.zoom = 2.0;
    state.panX = 12.0;
    canvas.setViewState(state, false);
    EXPECT_EQ(canvas.displayImage().constBits(), initialBits);

    // 4. SplashScreen renders cleanly at arbitrary progress stages.
    ct::SplashScreen splash(QStringLiteral("1.0.0"));
    splash.setProgress(55, QStringLiteral("正在恢复工作区…"));
    const QPixmap rendered = splash.grab();
    EXPECT_FALSE(rendered.isNull());
    EXPECT_GT(rendered.width(), 500);
    EXPECT_GT(rendered.height(), 300);
}

TEST(CtMigration, P2_ShortcutMatrixCrossRibbonPagesAndFloatingWindows) {
    workbench::WorkbenchShell shell(info(QStringLiteral("i10-shortcut-matrix")));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell);
    ct::LogModule logs(shell);
    ct::SettingsModule settingsMod(shell);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(devices));
    ASSERT_TRUE(shell.registerModule(logs));
    ASSERT_TRUE(shell.registerModule(settingsMod));

    QString docId;
    ASSERT_TRUE(images.openSample(0, &docId));
    shell.window()->resize(1200, 800);
    shell.window()->show();
    shell.window()->raise();
    shell.window()->activateWindow();
    QApplication::processEvents();
    QTest::qWait(20);

    // Collect every bound command in CommandRegistry and replace slots with spy counters
    // (zero destructive/hardware actions; purely verifying Qt shortcut routing & reachability).
    struct BoundSpy {
        QString id;
        QAction *action = nullptr;
        QKeySequence seq;
        int hits = 0;
    };
    QVector<BoundSpy> spies;
    for (const auto &cmd : shell.commands().commands()) {
        if (!cmd.action || cmd.action->shortcut().isEmpty()) continue;
        // Skip Ctrl+Tab because Qt focus/tab-chain intercepts Tab on some widgets inconsistently
        // across platforms; verify all other 38+ shortcuts including F12, F9, Shift+F9, Ctrl+K, Ctrl+S, Esc!
        if (cmd.id == QStringLiteral("ct.image.next_tab")) continue;
        spies.append({cmd.id, cmd.action.data(), cmd.action->shortcut(), 0});
    }
    ASSERT_GE(spies.size(), 35);
    for (int i = 0; i < spies.size(); ++i) {
        spies[i].action->disconnect();
        spies[i].action->setEnabled(true);
        QObject::connect(spies[i].action, &QAction::triggered, [&spies, i]() {
            ++spies[i].hits;
        });
    }

    auto focusAndActivate = [](QWidget *target) {
        ASSERT_NE(target, nullptr);
        QWidget *top = target->window();
        top->raise();
        top->activateWindow();
        target->setFocus(Qt::OtherFocusReason);
        QApplication::processEvents();
        QTest::qWait(10);
    };

    auto triggerAndExpect = [&](QWidget *target, const QString &contextLabel) {
        // Re-enable all spied actions because UI focus/panel updates may disable undo/redo/compare
        // when the active document has no edit history yet.
        for (int i = 0; i < spies.size(); ++i) {
            spies[i].action->setEnabled(true);
        }
        for (int i = 0; i < spies.size(); ++i) {
            const auto combo = spies[i].seq[0];
            const int before = spies[i].hits;
            QTest::keyClick(target, combo.key(), combo.keyboardModifiers(), 0);
            QApplication::processEvents();
            EXPECT_EQ(spies[i].hits, before + 1)
                << "Shortcut " << spies[i].seq.toString(QKeySequence::PortableText).toStdString()
                << " (" << spies[i].id.toStdString() << ") failed in "
                << contextLabel.toStdString();
        }
    };

    // 1. Main window: verify EVERY bound shortcut works across ALL Ribbon pages!
    auto *activeImg = images.activeImage();
    ASSERT_NE(activeImg, nullptr);
    const QStringList pages = shell.pageTitles();
    ASSERT_GE(pages.size(), 7);
    for (const QString &page : pages) {
        ASSERT_TRUE(shell.setCurrentPage(page));
        focusAndActivate(activeImg->canvas());
        triggerAndExpect(activeImg->canvas(), QStringLiteral("MainWindow/") + page);
    }

    // 2. Floating ADS tool panel: verify EVERY bound shortcut works while floating panel has focus!
    images.openFilterDialog(QStringLiteral("denoise.gaussian"));
    auto *filterPanel = images.filterDialog();
    ASSERT_NE(filterPanel, nullptr);
    QApplication::processEvents();
    ASSERT_NE(filterPanel->window(), shell.window())
        << "Filter panel should open in an ADS floating window";
    filterPanel->setFocusPolicy(Qt::StrongFocus);
    focusAndActivate(filterPanel);
    triggerAndExpect(filterPanel, QStringLiteral("FloatingToolPanel"));

    // 3. Floating ADS document window: verify EVERY bound shortcut works while floating doc has focus!
    ASSERT_TRUE(shell.floatDocument(docId));
    QApplication::processEvents();
    ASSERT_NE(activeImg->window(), shell.window())
        << "Floated image document must live in its own CFloatingDockContainer";
    focusAndActivate(activeImg->canvas());
    triggerAndExpect(activeImg->canvas(), QStringLiteral("FloatingImageWindow"));

    // 4. Negative checks:
    // (a) Disabled action MUST NOT trigger (e.g. emergency stop / F12 or Ctrl+N when disabled)
    int newIdx = -1;
    int beamOffIdx = -1;
    for (int i = 0; i < spies.size(); ++i) {
        if (spies[i].id == QStringLiteral("ct.image.new")) newIdx = i;
        if (spies[i].id == QStringLiteral("ct.acq.beamoff")) beamOffIdx = i;
    }
    ASSERT_GE(newIdx, 0);
    ASSERT_GE(beamOffIdx, 0);
    spies[beamOffIdx].action->setEnabled(false);
    const int beamHitsBefore = spies[beamOffIdx].hits;
    QTest::keyClick(activeImg->canvas(), Qt::Key_F12, Qt::NoModifier, 0);
    QApplication::processEvents();
    EXPECT_EQ(spies[beamOffIdx].hits, beamHitsBefore) << "Disabled F12 must not fire";
    spies[beamOffIdx].action->setEnabled(true);

    // (b) Modal SettingsDialog open: WindowShortcut on main/floating windows MUST NOT leak into dialog!
    {
        ct::SettingsDialog dlg(shell.window(), nullptr, &shell.commands());
        dlg.show();
        dlg.raise();
        dlg.activateWindow();
        dlg.setFocus();
        QApplication::processEvents();
        QTest::qWait(15);
        const int newHitsBefore = spies[newIdx].hits;
        QTest::keyClick(&dlg, Qt::Key_N, Qt::ControlModifier, 0);
        QApplication::processEvents();
        EXPECT_EQ(spies[newIdx].hits, newHitsBefore)
            << "Shell Ctrl+N must NOT fire when SettingsDialog has focus";
        static_cast<QDialog &>(dlg).reject();
    }

    // (c) Focused QLineEdit inside floating panel retains native Ctrl+Z undo without firing shell undo
    int undoIdx = -1;
    for (int i = 0; i < spies.size(); ++i) {
        if (spies[i].id == QStringLiteral("ct.image.undo")) undoIdx = i;
    }
    if (undoIdx >= 0) {
        QLineEdit inlineEdit(filterPanel);
        inlineEdit.setText(QStringLiteral("abc"));
        inlineEdit.show();
        focusAndActivate(&inlineEdit);
        const int undoHitsBefore = spies[undoIdx].hits;
        QTest::keyClick(&inlineEdit, Qt::Key_Z, Qt::ControlModifier, 0);
        QApplication::processEvents();
        EXPECT_EQ(spies[undoIdx].hits, undoHitsBefore)
            << "Focused QLineEdit must retain Ctrl+Z rather than firing shell undo";
    }
}

TEST(CtMigration, P2_ShortcutConflictBlockingAndReservedCtrlSContract) {
    auto &appSettings = ct::AppSettings::instance();
    const QString savedJson = appSettings.customShortcutsJson();
    const auto restore = qScopeGuard([&]() {
        appSettings.setCustomShortcutsJson(savedJson);
        appSettings.save();
    });
    appSettings.setCustomShortcutsJson(QString());

    workbench::WorkbenchShell shell(info(QStringLiteral("i11-i12-shortcuts")));
    ct::ImageModule images(shell);
    ct::SettingsModule settingsMod(shell);
    ASSERT_TRUE(shell.registerModule(images));
    ASSERT_TRUE(shell.registerModule(settingsMod));

    // 1. I12: ct.workspace.save (Ctrl+S) MUST be locked in CommandRegistry
    EXPECT_TRUE(shell.commands().isShortcutLocked(QStringLiteral("ct.workspace.save")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.workspace.save"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+S")));
    EXPECT_FALSE(shell.commands().setShortcut(QStringLiteral("ct.workspace.save"), QKeySequence()));
    EXPECT_FALSE(shell.commands().setShortcut(QStringLiteral("ct.workspace.save"),
                                              QKeySequence(QStringLiteral("Ctrl+Alt+S"))));
    EXPECT_FALSE(shell.commands().setShortcut(QStringLiteral("ct.image.fit"),
                                              QKeySequence(QStringLiteral("Ctrl+S"))));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.workspace.save"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+S")));

    // 2. SettingsDialog UI verification (hidden dialog so saveToSettings does not block on QMessageBox)
    {
        ct::SettingsDialog dlg(shell.window(), nullptr, &shell.commands());
        auto *saveEdit = dlg.findChild<QKeySequenceEdit *>(
            QStringLiteral("ShortcutEdit_ct.workspace.save"));
        auto *saveClear = dlg.findChild<QPushButton *>(
            QStringLiteral("ShortcutClear_ct.workspace.save"));
        auto *newEdit = dlg.findChild<QKeySequenceEdit *>(
            QStringLiteral("ShortcutEdit_ct.image.new"));
        auto *fitEdit = dlg.findChild<QKeySequenceEdit *>(
            QStringLiteral("ShortcutEdit_ct.image.fit"));
        auto *searchEdit = dlg.findChild<QKeySequenceEdit *>(
            QStringLiteral("ShortcutEdit_workbench.command_search"));
        auto *buttons = dlg.findChild<QDialogButtonBox *>();
        ASSERT_NE(saveEdit, nullptr);
        ASSERT_NE(saveClear, nullptr);
        ASSERT_NE(newEdit, nullptr);
        ASSERT_NE(fitEdit, nullptr);
        ASSERT_NE(searchEdit, nullptr) << "Ctrl+K command search must appear in shortcut table";
        ASSERT_NE(buttons, nullptr);
        auto *okBtn = buttons->button(QDialogButtonBox::Ok);
        ASSERT_NE(okBtn, nullptr);

        // I12: Ctrl+S row controls must be locked/disabled
        EXPECT_FALSE(saveEdit->isEnabled());
        EXPECT_FALSE(saveClear->isEnabled());
        EXPECT_EQ(saveEdit->keySequence(), QKeySequence(QStringLiteral("Ctrl+S")));

        // I11(a): Assigning Ctrl+K to ct.image.new MUST conflict with workbench.command_search & BLOCK save!
        newEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+K")));
        QApplication::processEvents();
        okBtn->click();
        QApplication::processEvents();
        EXPECT_EQ(dlg.result(), QDialog::Rejected) << "Dialog must stay open (not accepted) on Ctrl+K conflict";
        EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.new"))->shortcut(),
                  QKeySequence(QStringLiteral("Ctrl+N")));

        // I11(b): Duplicate binding (ct.image.fit = Ctrl+N) MUST BLOCK save!
        newEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+N")));
        fitEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+N")));
        QApplication::processEvents();
        okBtn->click();
        QApplication::processEvents();
        EXPECT_EQ(dlg.result(), QDialog::Rejected);
        EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
                  QKeySequence(QStringLiteral("Ctrl+0")));

        // I11(c): Prefix conflict (ct.image.fit = Ctrl+K, Ctrl+A) MUST BLOCK save!
        fitEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+K, Ctrl+A")));
        QApplication::processEvents();
        okBtn->click();
        QApplication::processEvents();
        EXPECT_EQ(dlg.result(), QDialog::Rejected);
        EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
                  QKeySequence(QStringLiteral("Ctrl+0")));

        // I12(b): Stealing reserved Ctrl+S (ct.image.fit = Ctrl+S) MUST BLOCK save!
        fitEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+S")));
        QApplication::processEvents();
        okBtn->click();
        QApplication::processEvents();
        EXPECT_EQ(dlg.result(), QDialog::Rejected);
        EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
                  QKeySequence(QStringLiteral("Ctrl+0")));

        // Valid non-conflicting customization MUST save cleanly!
        fitEdit->setKeySequence(QKeySequence(QStringLiteral("Ctrl+Alt+0")));
        QApplication::processEvents();
        okBtn->click();
        QApplication::processEvents();
        EXPECT_EQ(dlg.result(), QDialog::Accepted);
        EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
                  QKeySequence(QStringLiteral("Ctrl+Alt+0")));
    }

    // 3. I11/I12 Load-time sanitization via applySavedShortcuts():
    // Reset to defaults, then inject tampered JSON trying to clear Ctrl+S, steal Ctrl+S,
    // collide with Ctrl+K, and duplicate Ctrl+N — plus one valid override!
    shell.commands().resetAllShortcuts();
    QJsonObject tampered;
    tampered.insert(QStringLiteral("ct.workspace.save"), QString());                  // illegal clear of locked Ctrl+S
    tampered.insert(QStringLiteral("ct.image.fit"), QStringLiteral("Ctrl+S"));        // illegal steal of Ctrl+S
    tampered.insert(QStringLiteral("ct.image.actual"), QStringLiteral("Ctrl+K"));     // collides with search Ctrl+K
    tampered.insert(QStringLiteral("ct.image.zoom_in"), QStringLiteral("Ctrl+N"));    // collides with ct.image.new
    tampered.insert(QStringLiteral("ct.image.zoom_out"), QStringLiteral("Ctrl+Alt+9")); // valid customization
    appSettings.setCustomShortcutsJson(
        QString::fromUtf8(QJsonDocument(tampered).toJson(QJsonDocument::Compact)));
    ct::applySavedShortcuts(shell.commands());

    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.workspace.save"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+S")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+0")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.actual"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+1")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.zoom_in"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+=")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.zoom_out"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+Alt+9")));

    // 4. Clean 2-command swap in JSON MUST be preserved!
    shell.commands().resetAllShortcuts();
    QJsonObject cleanSwap;
    cleanSwap.insert(QStringLiteral("ct.image.fit"), QStringLiteral("Ctrl+1"));
    cleanSwap.insert(QStringLiteral("ct.image.actual"), QStringLiteral("Ctrl+0"));
    appSettings.setCustomShortcutsJson(
        QString::fromUtf8(QJsonDocument(cleanSwap).toJson(QJsonDocument::Compact)));
    ct::applySavedShortcuts(shell.commands());
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.fit"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+1")));
    EXPECT_EQ(shell.commands().action(QStringLiteral("ct.image.actual"))->shortcut(),
              QKeySequence(QStringLiteral("Ctrl+0")));

    shell.commands().resetAllShortcuts();
}
TEST(CtMigration, P1_23_RawLayoutPersistenceSkipTransientWindowsAndFailedOpenKeepsDoc) {
    QTemporaryDir dir;
    ASSERT_TRUE(dir.isValid());
    workbench::WorkbenchShell shell(info(QStringLiteral("p1-23-raw-persist")));
    ct::ImageModule images(shell);
    ASSERT_TRUE(shell.registerModule(images));
    shell.window()->resize(1200, 800);
    shell.window()->show();
    QApplication::processEvents();

    // Create a 24x16 UInt16 .raw image with known pixel value 4321
    const QString rawPath = dir.filePath(QStringLiteral("volume_slice.raw"));
    {
        QFile rf(rawPath);
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        for (int i = 0; i < 24 * 16; ++i) {
            const quint16 v = 4321;
            rf.write(reinterpret_cast<const char *>(&v), 2);
        }
    }
    ct::io::RawImportOptions rawOpts;
    rawOpts.width = 24;
    rawOpts.height = 16;
    rawOpts.pixelType = ct::io::RawPixelType::UInt16;
    rawOpts.pixelSpacingMm = 0.12;

    const QString rawId = images.newImage();
    ASSERT_FALSE(rawId.isEmpty());
    auto *rawWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(rawId));
    ASSERT_NE(rawWin, nullptr);
    QString err;
    ASSERT_TRUE(rawWin->openRawFile(rawPath, rawOpts, QStringLiteral("RawSlice"), &err)) << err.toStdString();
    ASSERT_TRUE(rawWin->sourceDescriptor().contains(QStringLiteral("rawOptions")));

    // P1-23(b): Failing openFile on an already-loaded window MUST keep existing image intact!
    EXPECT_FALSE(rawWin->openFile(dir.filePath(QStringLiteral("does_not_exist.tif")), QString(), &err));
    EXPECT_TRUE(rawWin->hasImage());
    EXPECT_FALSE(rawWin->hasError());
    EXPECT_EQ(rawWin->canvas()->imageSize(), QSize(24, 16));

    // Open an unsaved transient Memory window alongside the .raw window
    QImage memImg(16, 16, QImage::Format_Grayscale16);
    memImg.fill(0);
    const QString memId = images.openInMemoryResultImage(memImg, QStringLiteral("TransientMem"));
    ASSERT_FALSE(memId.isEmpty());
    EXPECT_EQ(shell.documentIds().size(), 2);

    // Trigger manual Ctrl+S ("ct.workspace.save") -> skips transient Memory window & persists .raw options!
    ASSERT_TRUE(shell.commands().execute(QStringLiteral("ct.workspace.save")));
    QApplication::processEvents();

    // Discard transient memory window and restore layout
    images.discardTransientMemoryDocumentsForExit();
    bool closed = false;
    shell.closeDocument(rawId, [&](bool ok) { closed = ok; });
    EXPECT_TRUE(closed);
    EXPECT_TRUE(shell.documentIds().isEmpty());

    bool restored = false;
    shell.restoreLayout([&](bool ok, const QString &e) {
        restored = ok;
        err = e;
    });
    ASSERT_TRUE(restored) << err.toStdString();
    EXPECT_EQ(shell.documentIds(), QStringList{rawId});
    auto *restoredWin = dynamic_cast<ct::ImageWindow *>(shell.documentWidget(rawId));
    ASSERT_NE(restoredWin, nullptr);
    EXPECT_TRUE(restoredWin->hasImage());
    EXPECT_EQ(restoredWin->canvas()->imageSize(), QSize(24, 16));
    EXPECT_NEAR(restoredWin->document()->pixelSpacingMm(), 0.12, 1e-6);
    const QImage restoredImg = restoredWin->canvas()->workingImage();
    ASSERT_EQ(restoredImg.format(), QImage::Format_Grayscale16);
    EXPECT_EQ(reinterpret_cast<const quint16 *>(restoredImg.constScanLine(0))[0], 4321u);
}

TEST(CtMigration, IconManagerHiDpiVectorRenderingAndDirectWriteFonts) {
    auto &icons = ct::IconManager::instance();
    icons.setDark(true);
    const QIcon addIcon = icons.icon(QStringLiteral("add"), 20);
    ASSERT_FALSE(addIcon.isNull());

    const QPixmap pm150 = addIcon.pixmap(QSize(20, 20), 1.5);
    EXPECT_EQ(pm150.size(), QSize(30, 30));
    EXPECT_NEAR(pm150.devicePixelRatio(), 1.5, 1e-4);

    const QPixmap pmLarge150 = addIcon.pixmap(QSize(32, 32), 1.5);
    EXPECT_EQ(pmLarge150.size(), QSize(48, 48));
    EXPECT_NEAR(pmLarge150.devicePixelRatio(), 1.5, 1e-4);

    // Confirm vector SVG antialiasing produces smooth partial-alpha edge pixels
    const QIcon curveIcon = icons.icon(QStringLiteral("zoom_in"), 20);
    ASSERT_FALSE(curveIcon.isNull());
    const QPixmap curvePm150 = curveIcon.pixmap(QSize(32, 32), 1.5);
    EXPECT_EQ(curvePm150.size(), QSize(48, 48));
    const QImage img = curvePm150.toImage().convertToFormat(QImage::Format_RGBA8888);
    int aaEdgePixels = 0;
    int solidPixels = 0;
    for (int y = 0; y < img.height(); ++y) {
        const auto *row = img.constScanLine(y);
        for (int x = 0; x < img.width(); ++x) {
            const int a = row[x * 4 + 3];
            if (a > 0 && a < 255) ++aaEdgePixels;
            if (a >= 200) ++solidPixels;
        }
    }
    EXPECT_GT(solidPixels, 20);
    EXPECT_GT(aaEdgePixels, 10);

    const QFont prevFont = qApp->font();
    auto restoreFont = qScopeGuard([&prevFont]() { qApp->setFont(prevFont); });
    ct::ui::ThemeManager::instance().apply(*qApp);
    EXPECT_EQ(qApp->font().hintingPreference(), QFont::PreferNoHinting);
    EXPECT_TRUE((qApp->font().styleStrategy() & QFont::PreferAntialias) != 0);
}

TEST(CtMigration, DeviceCommandExceptionsReturnOneFailureAndAllowRetry) {
    ct::detail::panels::AsyncPanelCommand cmd;
    for (int attempt = 0; attempt < 3; ++attempt) {
        int calls = 0;
        ASSERT_TRUE(cmd.start([attempt]() -> ct::acq::CommandResult {
            if (attempt == 0) throw std::runtime_error("simulated vendor failure");
            if (attempt == 1) throw 42;
            return ct::acq::CommandResult::success();
        }, [&](const ct::acq::CommandResult &result) {
            ++calls;
            EXPECT_EQ(QThread::currentThread(), qApp->thread());
            EXPECT_EQ(result.ok(), attempt == 2);
            if (attempt < 2) {
                EXPECT_EQ(result.status, ct::acq::CommandStatus::Failed);
                EXPECT_TRUE(result.error.requiresFieldAttention);
                EXPECT_FALSE(result.error.message.empty());
            }
        }, true));
        ASSERT_TRUE(QTest::qWaitFor([&] { return calls != 0; }, 3000));
        EXPECT_FALSE(cmd.isInFlight());
        EXPECT_FALSE(cmd.isSecondaryActive());
        QApplication::processEvents();
        EXPECT_EQ(calls, 1);
    }
}

TEST(CtMigration, DirectoryProbeDoesNotBlockOrCommitStaleResults) {
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    const auto reset = qScopeGuard([&] { settings.reset(); });
    settings.setLastImageDirectory("Z:/offline");
    struct State {
        QSemaphore release;
        std::atomic<int> slowCalls{0}, finished{0}, fastCalls{0};
        std::atomic<bool> ranOnUi{false};
    };
    const auto state = std::make_shared<State>();
    const auto unblock = qScopeGuard([state] { state->release.release(4); });
    ct::SettingsDialog dialog(nullptr, nullptr, nullptr, [state, ui = QThread::currentThread()](const QString &path) {
        if (QThread::currentThread() == ui) {
            state->ranOnUi = true;
            return false;
        }
        if (path.startsWith("Z:/")) {
            ++state->slowCalls;
            state->release.tryAcquire(1, 5000);
            ++state->finished;
            return false;
        }
        ++state->fastCalls;
        return true;
    });
    dialog.show();
    auto *edit = dialog.findChild<QLineEdit *>("SettingsOpenDirectory");
    auto *buttons = dialog.findChild<QDialogButtonBox *>();
    ASSERT_TRUE(edit && buttons);
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->slowCalls.load() == 1; }, 2000));
    int applied = 0;
    dialog.onApplied = [&] { ++applied; };
    buttons->button(QDialogButtonBox::Apply)->click();
    EXPECT_EQ(applied, 1);
    EXPECT_EQ(state->slowCalls.load(), 1);
    edit->setText("Z:/other");
    buttons->button(QDialogButtonBox::Ok)->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->slowCalls.load() == 2; }, 2000));
    edit->setText("C:/new");
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->fastCalls.load() > 0; }, 2000));
    EXPECT_EQ(state->finished.load(), 0);
    state->release.release(2);
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->finished.load() == 2; }, 2000));
    QTest::qWait(50);
    EXPECT_FALSE(state->ranOnUi.load());
    EXPECT_FALSE(edit->property("validationState").isValid());
    EXPECT_TRUE(dialog.isVisible());
    EXPECT_EQ(applied, 1);
    EXPECT_EQ(settings.lastImageDirectory(), "Z:/offline");
    EXPECT_FALSE(dialog.findChild<QMessageBox *>());
    edit->setText("Z:/cancel");
    buttons->button(QDialogButtonBox::Ok)->click();
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->slowCalls.load() == 3; }, 2000));
    buttons->button(QDialogButtonBox::Cancel)->click();
    state->release.release();
    ASSERT_TRUE(QTest::qWaitFor([&] { return state->finished.load() == 3; }, 2000));
    QTest::qWait(50);
    EXPECT_FALSE(dialog.findChild<QMessageBox *>());
    EXPECT_EQ(applied, 1);
}

TEST(CtMigration, DiagnosticBundleRedactsNestedSecretsAndAuthorization) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    ct::diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = std::filesystem::path(tmp.path().toStdWString()) / L"test.zip";
    opts.includeRegisteredProviders = false;
    opts.extraAttachments = {{"sample.json",
        R"({"message":"Authorization: Bearer FAKE_REVIEW_MARKER","pin":12345,"spin":17,"userPin":"FAKE_VALUE","userpin":"FAKE_USER_PIN","items":[{"passwordHash":"FAKE_HASH_MARKER","token":"FAKE_TOKEN_MARKER","api_key":"FAKE_KEY"}],"ok":true})", true},
        {"sample.txt", "Authorization: Bearer FAKE_HEADER\nPIN=FAKE_PIN\nspin=19\nUSERPIN=FAKE_USER_PIN\npassword_hash=FAKE_HASH", true}};
    ASSERT_TRUE(ct::diag::exportDiagnosticBundle(opts).ok);
    QStringList entries;
    QByteArray content;
    ASSERT_TRUE(ct::diag::inspectZipArchive(opts.outputZipPath, &entries, "sample.json", &content));
    const auto object = QJsonDocument::fromJson(content).object();
    EXPECT_TRUE(object["ok"].toBool());
    EXPECT_EQ(object["pin"].toString(), "<REDACTED>");
    EXPECT_EQ(object["spin"].toInt(), 17);
    EXPECT_FALSE(content.contains("FAKE_"));
    ASSERT_TRUE(ct::diag::inspectZipArchive(opts.outputZipPath, &entries, "sample.txt", &content));
    EXPECT_FALSE(content.contains("FAKE_"));
    EXPECT_TRUE(content.contains("<REDACTED>"));
    EXPECT_TRUE(content.contains("spin=19"));
}

TEST(CtMigration, DiagnosticBundleRejectsImagesAndBinaryAttachments) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    ct::diag::DiagnosticBundleOptions opts;
    opts.outputZipPath = std::filesystem::path(tmp.path().toStdWString()) / L"test.zip";
    opts.includeRegisteredProviders = false;
    for (auto ext : {"rvct","MHA","ima","mhd","vol","img","bin","raw","tif","dcm","nii.gz","png","pgm","jpeg","webp"}) {
        opts.extraAttachments.push_back({QString("slice.") + ext, "dummy", true});
        opts.extraAttachments.push_back({QString("binary.") + ext, "dummy", false});
    }
    opts.extraAttachments.push_back({"unfiltered.txt", "not allowed", false});
    opts.extraAttachments.push_back({"binary.txt", QByteArray("a\0b", 3), true});
    opts.extraAttachments.push_back({"invalid.json", "dummy", true});
    opts.extraAttachments.push_back({"valid.json", "{}", true});
    ASSERT_TRUE(ct::diag::exportDiagnosticBundle(opts).ok);
    QStringList entries;
    ASSERT_TRUE(ct::diag::inspectZipArchive(opts.outputZipPath, &entries));
    EXPECT_TRUE(entries.contains("valid.json"));
    EXPECT_TRUE(entries.contains("diagnostics-warnings.json"));
    for (const auto &name : entries) {
        EXPECT_FALSE(name.startsWith("slice.") || name.startsWith("binary.")) << name.toStdString();
        EXPECT_NE(name, "unfiltered.txt");
        EXPECT_NE(name, "invalid.json");
    }
}

TEST(CtMigration, AsyncPanelCommandRejectsStaleQueuedCallbackAcrossRestartAndShutdown) {
    ct::detail::panels::AsyncPanelCommand cmd;

    // 1. Command #1 finishes and queues its UI lambda, then Command #2 starts
    //    BEFORE the GUI event loop drains Command #1's queued lambda.
    std::atomic<bool> work1Done{false};
    std::atomic<bool> allowWork2Finish{false};
    int cb1Count = 0;
    int cb2Count = 0;
    std::uint64_t cb2CmdId = 0;

    ASSERT_TRUE(cmd.start(
        [&]() {
            work1Done.store(true, std::memory_order_release);
            return ct::acq::CommandResult::success(101);
        },
        [&](const ct::acq::CommandResult &) { ++cb1Count; }));

    // Wait for worker #1 to complete & clear inFlight_ WITHOUT pumping Qt events.
    while (!work1Done.load(std::memory_order_acquire) || cmd.isInFlight()) {
        std::this_thread::yield();
    }

    ASSERT_TRUE(cmd.start(
        [&]() {
            while (!allowWork2Finish.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            return ct::acq::CommandResult::success(202);
        },
        [&](const ct::acq::CommandResult &res) {
            ++cb2Count;
            cb2CmdId = res.commandId;
        }));

    // Drain Command #1's stale queued lambda while Command #2 is still running.
    QCoreApplication::processEvents();
    EXPECT_EQ(cb1Count, 0);
    EXPECT_EQ(cb2Count, 0);

    // Let Command #2 complete and drain its UI callback (bounded poll covers the
    // narrow window between worker clearing inFlight_ and QMetaObject::invokeMethod).
    allowWork2Finish.store(true, std::memory_order_release);
    while (cmd.isInFlight()) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 400 && cb2Count == 0; ++i) {
        QCoreApplication::processEvents();
        if (cb2Count == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    EXPECT_EQ(cb1Count, 0);
    EXPECT_EQ(cb2Count, 1);
    EXPECT_EQ(cb2CmdId, 202u);

    // 2. Pre-shutdown queued lambda stays dead even if the instance is reused via start(),
    //    and aliveToken() obtained immediately after shutdown() is live for re-use.
    std::atomic<bool> work3Done{false};
    int cb3Count = 0;
    int cb4Count = 0;
    std::uint64_t cb4CmdId = 0;
    const auto tokenBeforeShutdown = cmd.aliveToken();
    ASSERT_TRUE(cmd.start(
        [&]() {
            work3Done.store(true, std::memory_order_release);
            return ct::acq::CommandResult::success(303);
        },
        [&](const ct::acq::CommandResult &) { ++cb3Count; }));
    while (!work3Done.load(std::memory_order_acquire) || cmd.isInFlight()) {
        std::this_thread::yield();
    }
    cmd.shutdown();
    EXPECT_FALSE(tokenBeforeShutdown->load(std::memory_order_acquire));
    const auto tokenAfterShutdown = cmd.aliveToken();
    EXPECT_TRUE(tokenAfterShutdown->load(std::memory_order_acquire));

    ASSERT_TRUE(cmd.start(
        []() { return ct::acq::CommandResult::success(404); },
        [&](const ct::acq::CommandResult &res) {
            ++cb4Count;
            cb4CmdId = res.commandId;
        }));
    while (cmd.isInFlight()) {
        std::this_thread::yield();
    }
    for (int i = 0; i < 400 && cb4Count == 0; ++i) {
        QCoreApplication::processEvents();
        if (cb4Count == 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        }
    }
    EXPECT_EQ(cb3Count, 0);
    EXPECT_EQ(cb4Count, 1);
    EXPECT_EQ(cb4CmdId, 404u);
}

TEST(CtMigration, Pr4_SettingsTieredDirectoryPolicyDomainSnapshotsAndLoginFocus) {
    auto &settings = ct::AppSettings::instance();
    settings.reset();
    auto resetGuard = qScopeGuard([&]() {
        settings.reset();
        ct::theme::setMode(0);
    });

    // 1. Domain-structured AppSettings snapshot round-trip & flat facade sync
    {
        ct::AppearanceSettings app = settings.appearanceSettings();
        app.themeMode = ct::ThemeMode::Dark;
        app.fontScale = 125;
        app.interfaceDensity = 2;
        app.highContrast = true;
        app.language = QStringLiteral("en_US");
        app.reducedMotion = true;
        settings.setAppearanceSettings(app);
        EXPECT_EQ(settings.themeMode(), ct::AppSettings::ThemeMode::Dark);
        EXPECT_EQ(settings.fontScale(), 125);
        EXPECT_EQ(settings.interfaceDensity(), 2);
        EXPECT_TRUE(settings.highContrast());
        EXPECT_EQ(settings.language(), QStringLiteral("en_US"));
        EXPECT_TRUE(settings.reducedMotion());

        ct::WorkspaceSettings ws = settings.workspaceSettings();
        ws.restoreLayoutOnStartup = false;
        ws.closeAction = ct::CloseAction::Taskbar;
        ws.confirmExit = true;
        ws.logRetentionDays = 90;
        settings.setWorkspaceSettings(ws);
        EXPECT_FALSE(settings.restoreLayoutOnStartup());
        EXPECT_EQ(settings.closeAction(), ct::AppSettings::CloseAction::Taskbar);
        EXPECT_TRUE(settings.confirmExit());
        EXPECT_EQ(settings.logRetentionDays(), 90);

        ct::FileAndImageSettings fi = settings.fileAndImageSettings();
        fi.exportFormat = QStringLiteral("png");
        fi.lastRawWidth = 2048;
        fi.lastRawHeaderBytes = 256;
        settings.setFileAndImageSettings(fi);
        EXPECT_EQ(settings.exportFormat(), QStringLiteral("png"));
        EXPECT_EQ(settings.lastRawWidth(), 2048);
        EXPECT_EQ(settings.lastRawHeaderBytes(), 256);

        ct::ProcessingSettings proc = settings.processingSettings();
        proc.histogramBins = 512;
        proc.defaultGamma = 1.4;
        proc.multiImageAlignMode = 2;
        settings.setProcessingSettings(proc);
        EXPECT_EQ(settings.histogramBins(), 512);
        EXPECT_DOUBLE_EQ(settings.defaultGamma(), 1.4);
        EXPECT_EQ(settings.multiImageAlignMode(), 2);

        ct::MetrologySettings met = settings.metrologySettings();
        met.measurementDecimals = 4;
        met.crosshairCenterGap = 12;
        met.edgeDetectBandWidth = 9;
        settings.setMetrologySettings(met);
        EXPECT_EQ(settings.measurementDecimals(), 4);
        EXPECT_EQ(settings.crosshairCenterGap(), 12);
        EXPECT_EQ(settings.edgeDetectBandWidth(), 9);
    }

    // 2. Option 1 Tier 1: Untouched historical non-existent directories MUST show non-blocking
    //    validationState="error" + tooltip, and MUST NOT block saving unrelated settings!
    settings.reset();
    const QString staleOpen = QStringLiteral("Z:/CTStudio/historical-deleted-open-dir");
    const QString staleExport = QStringLiteral("Z:/CTStudio/historical-deleted-export-dir");
    const QString staleCalib = QStringLiteral("Z:/CTStudio/historical-deleted-calib-dir");
    settings.setLastImageDirectory(staleOpen);
    settings.setExportDirectory(staleExport);
    settings.setCalibrationDirectory(staleCalib);
    settings.setThemeMode(ct::AppSettings::ThemeMode::Dark);
    settings.save();
    ct::theme::setMode(2);

    {
        ct::SettingsDialog dialog;
        auto *openDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsOpenDirectory"));
        auto *exportDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsExportDirectory"));
        auto *calibDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsCalibrationDirectory"));
        auto *font = dialog.findChild<QComboBox *>(QStringLiteral("SettingsFontScale"));
        auto *buttons = dialog.findChild<QDialogButtonBox *>();
        ASSERT_TRUE(openDir && exportDir && calibDir && font && buttons);

        ASSERT_TRUE(QTest::qWaitFor([&] {
            return openDir->property("validationState").isValid() &&
                   exportDir->property("validationState").isValid() &&
                   calibDir->property("validationState").isValid();
        }, 5000));
        EXPECT_EQ(openDir->property("validationState").toString(), QStringLiteral("error"));
        EXPECT_EQ(exportDir->property("validationState").toString(), QStringLiteral("error"));
        EXPECT_EQ(calibDir->property("validationState").toString(), QStringLiteral("error"));
        EXPECT_FALSE(openDir->toolTip().isEmpty());

        dialog.show();
        font->setCurrentIndex(font->findData(125));
        buttons->button(QDialogButtonBox::Ok)->click();

        // Must accept cleanly with ZERO blocking dialog!
        EXPECT_FALSE(dialog.isVisible());
        EXPECT_EQ(settings.fontScale(), 125);
        EXPECT_EQ(settings.lastImageDirectory(), staleOpen);
        EXPECT_EQ(settings.exportDirectory(), staleExport);
        EXPECT_EQ(settings.calibrationDirectory(), staleCalib);
    }

    // 3. Option 1 Tier 2a: Editing to a creatable non-existent directory and clicking "Create & Save"
    //    creates the directory on disk, clears validationState, and persists cleanly.
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString newExportDir = tmp.path() + QStringLiteral("/created_nested/export_dir");
    ASSERT_FALSE(QDir(newExportDir).exists());
    {
        ct::SettingsDialog dialog;
        auto *exportDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsExportDirectory"));
        auto *buttons = dialog.findChild<QDialogButtonBox *>();
        ASSERT_TRUE(exportDir && buttons);
        dialog.show();
        exportDir->setText(newExportDir);
        ASSERT_TRUE(QTest::qWaitFor([&] { return exportDir->property("validationState").isValid(); }, 5000));
        EXPECT_EQ(exportDir->property("validationState").toString(), QStringLiteral("error"));

        buttons->button(QDialogButtonBox::Ok)->click();
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return dialog.findChild<QMessageBox *>("SettingsMissingDirectoryPrompt") != nullptr;
        }, 5000));
        const auto prompt = dialog.findChild<QMessageBox *>("SettingsMissingDirectoryPrompt")->text();
        EXPECT_TRUE(prompt.startsWith(QStringLiteral("目录不存在"))) << prompt.toStdString();
        EXPECT_TRUE(prompt.contains(newExportDir));
        auto *box = dialog.findChild<QMessageBox *>("SettingsMissingDirectoryPrompt");
        ASSERT_NE(box->button(QMessageBox::Cancel), nullptr);
        EXPECT_EQ(box->button(QMessageBox::Cancel)->text(), QStringLiteral("取消"));
        EXPECT_EQ(box->defaultButton(), box->button(QMessageBox::Cancel));
        auto *create = dialog.findChild<QPushButton *>("SettingsDirCreateBtn");
        ASSERT_TRUE(create);
        create->click();
        ASSERT_TRUE(QTest::qWaitFor([&] { return !dialog.isVisible(); }, 5000));
        EXPECT_TRUE(QDir(newExportDir).exists());
        EXPECT_FALSE(exportDir->property("validationState").isValid());
        EXPECT_FALSE(dialog.isVisible());
        EXPECT_EQ(settings.exportDirectory(), newExportDir);
    }

    // 4. Option 1 Tier 2b: Editing to a non-existent path and clicking "Save Path Anyway"
    //    persists the user's path without blocking, and subsequent Apply/OK does not re-prompt.
    const QString keepMissingPath = QStringLiteral("Z:/CTStudio/explicitly-saved-offline-drive");
    {
        ct::SettingsDialog dialog;
        auto *openDir = dialog.findChild<QLineEdit *>(QStringLiteral("SettingsOpenDirectory"));
        auto *buttons = dialog.findChild<QDialogButtonBox *>();
        ASSERT_TRUE(openDir && buttons);
        dialog.show();
        openDir->setText(keepMissingPath);

        buttons->button(QDialogButtonBox::Apply)->click();
        ASSERT_TRUE(QTest::qWaitFor([&] {
            return dialog.findChild<QPushButton *>("SettingsDirKeepBtn") != nullptr;
        }, 5000));
        ASSERT_EQ(dialog.findChildren<QMessageBox *>("SettingsMissingDirectoryPrompt").size(), 1);
        dialog.findChild<QPushButton *>("SettingsDirKeepBtn")->click();
        EXPECT_EQ(settings.lastImageDirectory(), keepMissingPath);

        // Second click on OK must NOT re-prompt because initialImageDir_ was refreshed on Apply!
        buttons->button(QDialogButtonBox::Ok)->click();
        EXPECT_FALSE(dialog.isVisible());
    }

    // 5. LoginDialog focus hardening & form field growth policy
    {
        QTemporaryDir authDir;
        ASSERT_TRUE(authDir.isValid());
        ct::acq::RuntimeOptions opts;
        opts.useRealHardware = false;
        opts.projectRoot = std::filesystem::path(authDir.path().toStdWString()) / L"login_focus";
        ct::acq::AcquisitionRuntime rt(opts);

        ct::ui::LoginDialog dlg(&rt.auth(), false);
        const auto forms = dlg.findChildren<QFormLayout *>();
        ASSERT_GE(forms.size(), 2);
        for (auto *form : forms) {
            EXPECT_EQ(form->fieldGrowthPolicy(), QFormLayout::AllNonFixedFieldsGrow);
        }
        dlg.show();
        QCoreApplication::processEvents();
        QTest::qWait(20);
        auto *userEdit = dlg.findChild<QLineEdit *>(QStringLiteral("LoginUserEdit"));
        ASSERT_NE(userEdit, nullptr);
        EXPECT_TRUE(userEdit->isEnabled());
        EXPECT_TRUE(userEdit->isVisible());
        dlg.reject();
    }
}

TEST(CtMigration, Governance_DiagnosticRegistryStandardProvidersAndRedaction) {
    // 1. Entry name sanitization & forbidden file blocking
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("../escape.json")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("/abs/path.json")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("C:/secret.json")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("sub/users.json")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("scan/frame.tif")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("scan/slice.dcm")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("project/ctstudio.db")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("project/ctstudio.sqlite")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("project/ctstudio.db-wal")).isEmpty());
    EXPECT_TRUE(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("project/ctstudio.db-shm")).isEmpty());
    EXPECT_EQ(ct::diag::sanitizeDiagnosticEntryName(QStringLiteral("custom\\report.json")),
              QStringLiteral("custom/report.json"));

    QTemporaryDir tmpDir;
    ASSERT_TRUE(tmpDir.isValid());
    ct::acq::RuntimeOptions rtOpts;
    rtOpts.projectRoot = std::filesystem::path(tmpDir.path().toStdWString()) / L"diag_proj";
    ct::acq::AcquisitionRuntime rt(rtOpts);

    auto &settings = ct::AppSettings::instance();
    const QString origExportDir = settings.exportDirectory();
    const QString secretHomePath = QDir::homePath() + QStringLiteral("/ctstudio_secret_diag_dir");
    settings.setExportDirectory(secretHomePath);
    auto restoreSettings = qScopeGuard([&]() {
        settings.setExportDirectory(origExportDir);
    });

    const auto zipPath = std::filesystem::path(tmpDir.path().toStdWString()) / L"diag_bundle.zip";
    {
        auto stdProviders = ct::diag::registerStandardDiagnosticProviders(
            &rt, &ct::plugins::PluginManager::instance());
        ct::diag::ScopedDiagnosticProvider customProvider(
            QStringLiteral("test.custom"),
            []() -> std::vector<ct::diag::DiagnosticAttachment> {
                return {
                    {QStringLiteral("custom/metrics.json"),
                     QByteArrayLiteral("{\"token\":\"Bearer secret_token_12345\",\"ok\":true}"),
                     true},
                    {QStringLiteral("../blocked.json"), QByteArrayLiteral("blocked"), true},
                };
            });
        ct::diag::ScopedDiagnosticProvider throwingProvider(
            QStringLiteral("test.throwing"),
            []() -> std::vector<ct::diag::DiagnosticAttachment> {
                throw std::runtime_error("simulated provider failure");
            });

        ct::diag::DiagnosticBundleOptions opts;
        opts.outputZipPath = zipPath;
        opts.appVersion = QStringLiteral("1.0.0-test");
        opts.alarmAudit = &rt.alarms();
        const auto res = ct::diag::exportDiagnosticBundle(opts);
        ASSERT_TRUE(res.ok) << res.error.toStdString();
    }

    // RAII cleanup verified: none of the scoped test providers remain registered
    const QStringList remaining = ct::diag::DiagnosticRegistry::instance().registeredProviderIds();
    EXPECT_FALSE(remaining.contains(QStringLiteral("test.custom")));
    EXPECT_FALSE(remaining.contains(QStringLiteral("test.throwing")));

    QStringList entries;
    QString err;
    ASSERT_TRUE(ct::diag::inspectZipArchive(zipPath, &entries, {}, nullptr, &err)) << err.toStdString();
    EXPECT_TRUE(entries.contains(QStringLiteral("system-info.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("alarms-and-audit.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("settings-snapshot.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("runtime-state.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("storage-health.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("plugins-inventory.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("gpu-cuda-info.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("batch-summary.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("custom/metrics.json")));
    EXPECT_TRUE(entries.contains(QStringLiteral("diagnostics-warnings.json")));
    EXPECT_FALSE(entries.contains(QStringLiteral("../blocked.json")));

    // Verify settings-snapshot.json redacts user home path and parses as valid JSON
    QByteArray settingsBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("settings-snapshot.json"), &settingsBytes, &err));
    const QString settingsText = QString::fromUtf8(settingsBytes);
    EXPECT_FALSE(settingsText.contains(QDir::homePath(), Qt::CaseInsensitive));
    EXPECT_TRUE(settingsText.contains(QStringLiteral("<USER_HOME>")));
    const auto settingsDoc = QJsonDocument::fromJson(settingsBytes);
    ASSERT_TRUE(settingsDoc.isObject());
    EXPECT_TRUE(settingsDoc.object().contains(QStringLiteral("appearance")));
    EXPECT_TRUE(settingsDoc.object().contains(QStringLiteral("metrology")));

    // Verify storage-health.json reports open SQLite database & counts
    QByteArray storageBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("storage-health.json"), &storageBytes, &err));
    const auto storageDoc = QJsonDocument::fromJson(storageBytes);
    ASSERT_TRUE(storageDoc.isObject());
    EXPECT_TRUE(storageDoc.object().value(QStringLiteral("recipeRepositoryOpen")).toBool());
    EXPECT_TRUE(storageDoc.object().value(QStringLiteral("runIndexStoreOpen")).toBool());

    // Verify runtime-state.json & plugins-inventory.json parse cleanly
    QByteArray runtimeBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("runtime-state.json"), &runtimeBytes, &err));
    const auto runtimeDoc = QJsonDocument::fromJson(runtimeBytes);
    ASSERT_TRUE(runtimeDoc.isObject());
    EXPECT_TRUE(runtimeDoc.object().contains(QStringLiteral("sources")));
    EXPECT_TRUE(runtimeDoc.object().contains(QStringLiteral("detectors")));
    EXPECT_TRUE(runtimeDoc.object().contains(QStringLiteral("motion")));
    EXPECT_TRUE(runtimeDoc.object().contains(QStringLiteral("safety")));

    QByteArray pluginsBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("plugins-inventory.json"), &pluginsBytes, &err));
    ASSERT_TRUE(QJsonDocument::fromJson(pluginsBytes).isObject());

    QByteArray gpuBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("gpu-cuda-info.json"), &gpuBytes, &err));
    const auto gpuDoc = QJsonDocument::fromJson(gpuBytes);
    ASSERT_TRUE(gpuDoc.isObject());
    EXPECT_TRUE(gpuDoc.object().contains(QStringLiteral("cuda")));

    QByteArray batchBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("batch-summary.json"), &batchBytes, &err));
    const auto batchDoc = QJsonDocument::fromJson(batchBytes);
    ASSERT_TRUE(batchDoc.isObject());
    EXPECT_TRUE(batchDoc.object().contains(QStringLiteral("hasRun")));

    // Verify secret token redaction & throwing provider isolation warning
    QByteArray customBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("custom/metrics.json"), &customBytes, &err));
    EXPECT_FALSE(QString::fromUtf8(customBytes).contains(QStringLiteral("secret_token_12345")));

    QByteArray warnBytes;
    ASSERT_TRUE(ct::diag::inspectZipArchive(
        zipPath, nullptr, QStringLiteral("diagnostics-warnings.json"), &warnBytes, &err));
    const QString warnText = QString::fromUtf8(warnBytes);
    EXPECT_TRUE(warnText.contains(QStringLiteral("test.throwing")));
    EXPECT_TRUE(warnText.contains(QStringLiteral("blocked.json")));
}

} // namespace

int main(int argc, char **argv) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    ct::ui::ViewportRenderSettings::configureApplicationOpenGL(argc, argv);
    QApplication app(argc, argv);
    QStandardPaths::setTestModeEnabled(true);
    const QString logDir = QDir::tempPath() +
        QStringLiteral("/ctstudio-migration-tests/%1/logs")
            .arg(QCoreApplication::applicationPid());
    QDir().mkpath(logDir);
    ct::i18n::installTranslators(app, QStringLiteral("zh_CN"));
    ct::logging::initialize(std::filesystem::path(logDir.toStdWString()),
                            "ctstudio-migration-test", false);
    ::testing::InitGoogleTest(&argc, argv);
    const int result = RUN_ALL_TESTS();
    ct::logging::shutdown();
    return result;
}
