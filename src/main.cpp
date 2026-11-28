#include "AppSettings.h"
#include "CtModules.h"
#include "IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "SettingsDialog.h"
#include "SplashScreen.h"
#include "Theme.h"

#include <DockManager.h>
#include <workbench/WorkbenchShell.h>
#include <workbench/Services.h>

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QDir>
#include <QFile>
#include <QMessageBox>
#include <QStandardPaths>
#include <QTimer>

#include <cstdlib>
#include <filesystem>
#include <array>
#include <memory>

namespace {
void routeQtMessages(QtMsgType type, const QMessageLogContext &,
                     const QString &message) {
    using Level = ct::logging::Level;
    const auto text = message.toStdString();
    switch (type) {
    case QtDebugMsg: ct::logging::log(Level::Debug, "qt", text); break;
    case QtInfoMsg: ct::logging::log(Level::Info, "qt", text); break;
    case QtWarningMsg: ct::logging::log(Level::Warn, "qt", text); break;
    case QtCriticalMsg: ct::logging::log(Level::Error, "qt", text); break;
    case QtFatalMsg: ct::logging::log(Level::Critical, "qt", text); std::abort();
    }
}

int snapshot(workbench::WorkbenchShell &shell, ct::ImageModule &images,
             const QString &directory) {
    if (!QDir().mkpath(directory)) return 2;
    auto *window = shell.window();
    const QStringList pages{QStringLiteral("文件"), QStringLiteral("图像"),
                            QStringLiteral("工作区"), QStringLiteral("设备"),
                            QStringLiteral("设置")};
    QStringList results;
    int failures = 0;
    for (const auto &page : pages) {
        const bool saved = shell.setCurrentPage(page) &&
            (QApplication::processEvents(),
            window->grab().save(QDir(directory).filePath(page + QStringLiteral(".png"))));
        results << page + (saved ? QStringLiteral(": pass") : QStringLiteral(": fail"));
        failures += !saved;
    }
    shell.setCurrentPage(QStringLiteral("图像"));
    images.openDemoImages();
    QApplication::processEvents();
    const bool four = window->grab().save(QDir(directory).filePath(
        QStringLiteral("四图分屏.png")));
    results << QStringLiteral("四图分屏: %1").arg(four ? "pass" : "fail");
    failures += !four;
    const bool focused = shell.toggleDocumentFocus();
    QApplication::processEvents();
    const bool focus = focused && window->grab().save(QDir(directory).filePath(
        QStringLiteral("专注模式.png")));
    results << QStringLiteral("专注模式: %1").arg(focus ? "pass" : "fail");
    failures += !focus;
    if (focused) shell.toggleDocumentFocus();
    const QString floatingId = QStringLiteral("image.4");
    const bool floated = shell.floatDocument(floatingId);
    QApplication::processEvents();
    auto *floatingContent = shell.documentWidget(floatingId);
    const bool floatSaved = floated && floatingContent &&
        floatingContent->window() != window &&
        floatingContent->window()->grab().save(QDir(directory).filePath(
            QStringLiteral("浮动窗口.png")));
    results << QStringLiteral("浮动窗口: %1").arg(floatSaved ? "pass" : "fail");
    failures += !floatSaved;
    if (floated) shell.dockDocument(floatingId);
    ct::SettingsDialog dialog(window);
    bool settingsSaved = false;
    QTimer::singleShot(0, &dialog, [&]() {
        QApplication::processEvents();
        settingsSaved = dialog.grab().save(QDir(directory).filePath(
            QStringLiteral("设置对话框.png")));
        dialog.close();
    });
    dialog.exec();
    results << QStringLiteral("设置对话框: %1").arg(settingsSaved ? "pass" : "fail");
    failures += !settingsSaved;
    const auto priorTheme = shell.appearance().themeMode();
    for (const auto mode : {workbench::ThemeMode::Light,
                            workbench::ThemeMode::Dark}) {
        ct::theme::applyAppearance(static_cast<int>(mode));
        QApplication::processEvents();
        const QString name = mode == workbench::ThemeMode::Light
            ? QStringLiteral("浅色.png") : QStringLiteral("深色.png");
        const bool saved = window->grab().save(QDir(directory).filePath(name));
        results << name + (saved ? QStringLiteral(": pass") : QStringLiteral(": fail"));
        failures += !saved;
    }
    ct::theme::applyAppearance(static_cast<int>(priorTheme));
    const QSize priorSize = window->size();
    window->resize(960, 600);
    QApplication::processEvents();
    const bool narrow = window->grab().save(QDir(directory).filePath(
        QStringLiteral("窄窗口.png")));
    results << QStringLiteral("窄窗口: %1").arg(narrow ? "pass" : "fail");
    failures += !narrow;
    window->resize(priorSize);
    ct::SplashScreen splashPreview(QApplication::applicationVersion());
    splashPreview.setProgress(68, QStringLiteral("正在恢复工作区布局与图像…"));
    const bool splashSaved = splashPreview.grab().save(
        QDir(directory).filePath(QStringLiteral("启动界面.png")));
    results << QStringLiteral("启动界面: %1").arg(splashSaved ? "pass" : "fail");
    failures += !splashSaved;
    QFile report(QDir(directory).filePath(QStringLiteral("report.txt")));
    if (report.open(QIODevice::WriteOnly | QIODevice::Text))
        report.write(results.join(QLatin1Char('\n')).toUtf8());
    return failures ? 3 : 0;
}
} // namespace

int main(int argc, char *argv[]) {
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    workbench::WorkbenchShell::prepareHighDpi();
    QApplication application(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));

    QCommandLineParser parser;
    parser.setApplicationDescription(QStringLiteral("CTStudio 图像工作区"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption snapshotOption(QStringLiteral("ui-snapshot"),
        QStringLiteral("执行界面验收并保存 PNG。"), QStringLiteral("dir"));
    QCommandLineOption noRestoreOption(QStringLiteral("no-restore"),
        QStringLiteral("本次启动不恢复布局。"));
    parser.addOption(snapshotOption);
    parser.addOption(noRestoreOption);
    parser.addPositionalArgument(QStringLiteral("images"),
        QStringLiteral("启动时打开的图像文件。"), QStringLiteral("[images...]"));
    parser.process(application);

    const bool takingSnapshot = parser.isSet(snapshotOption);
    std::unique_ptr<ct::SplashScreen> splash;
    if (!takingSnapshot) {
        splash = std::make_unique<ct::SplashScreen>(
            QApplication::applicationVersion());
        splash->show();
        splash->setProgress(8, QStringLiteral("正在初始化日志与配置系统…"));
    }
    const auto advanceSplash = [&splash](int percent, const QString &stage) {
        if (splash) splash->setProgress(percent, stage);
    };

    QString dataDirectory = QStandardPaths::writableLocation(
        QStandardPaths::AppLocalDataLocation);
    if (dataDirectory.isEmpty())
        dataDirectory = QStandardPaths::writableLocation(
            QStandardPaths::HomeLocation) + QStringLiteral("/.ctstudio");
    const auto logDirectory = std::filesystem::path(dataDirectory.toStdWString()) /
                              std::filesystem::path(L"logs");
    ct::logging::pruneOldFiles(logDirectory, "CTStudio",
                               ct::AppSettings::instance().logRetentionDays());
    ct::logging::initialize(logDirectory, "CTStudio", true);
    qInstallMessageHandler(routeQtMessages);

    advanceSplash(20, QStringLiteral("正在加载精密工业主题引擎…"));
    // Consolidate ADS stylesheets into the single global QApplication QSS layer
    // so theme/font-scale/high-contrast changes trigger 1 repolish instead of 15+.
    ads::CDockManager::setConfigFlag(ads::CDockManager::DisableStylesheet, true);
    ct::theme::apply(application);

    advanceSplash(35, QStringLiteral("正在构建多视图停靠工作台…"));
    const bool initialDark = ct::theme::isDark();
    const QColor initialAccent = ct::theme::tokens(initialDark).accent;
    workbench::ApplicationInfo info{
        QStringLiteral("ctstudio"), QStringLiteral("CTStudio"),
        QStringLiteral("CTStudio"), QStringLiteral("1.0.0"), {},
        initialAccent.name(QColor::HexRgb),
        QCoreApplication::applicationDirPath() + QStringLiteral("/resources/icons/fluent")};
    workbench::WorkbenchShell shell(info);
    shell.setHostManagesAppTheme(true);
    shell.setInterfaceScale(ct::AppSettings::instance().fontScale());
    const auto syncShellAppearance = [&shell](bool dark) {
        const auto rawMode = static_cast<workbench::ThemeMode>(ct::theme::mode());
        const auto targetMode = (dark && rawMode == workbench::ThemeMode::Light)
                                    ? workbench::ThemeMode::Dark
                                    : rawMode;
        const QColor targetAccent = ct::theme::tokens(dark).accent;
        shell.appearance().setAppearance(targetMode, targetAccent);
    };
    syncShellAppearance(initialDark);

    const auto applyChromeIcons = [&shell]() {
        auto &icons = ct::IconManager::instance();
        shell.setChromeIcons({icons.icon(QStringLiteral("image"), 24),
            icons.icon(QStringLiteral("search"), 18),
            icons.icon(QStringLiteral("add"), 18),
            icons.icon(QStringLiteral("pin_16_regular.svg"), 14),
            icons.icon(QStringLiteral("pin_16_filled.svg"), 14)});
    };
    applyChromeIcons();
    shell.setStatusField(QStringLiteral("product"),
        QStringLiteral("Qt 6 · SARibbon · Qt ADS · spdlog"));
    QObject::connect(&ct::theme::Events::instance(), &ct::theme::Events::changed,
                     shell.window(),
                     [&shell, &syncShellAppearance, &applyChromeIcons,
                      lastChromeDark = initialDark](bool dark) mutable {
        syncShellAppearance(dark);
        shell.setInterfaceScale(ct::AppSettings::instance().fontScale());
        if (dark != lastChromeDark) {
            lastChromeDark = dark;
            applyChromeIcons();
        }
    });

    advanceSplash(52, QStringLiteral("正在注册图像、设备与日志模块…"));
    ct::ImageModule images(shell);
    ct::DeviceModule devices(shell);
    ct::LogModule logs(shell);
    ct::SettingsModule settings(shell);
    const std::array<workbench::IWorkbenchModule *, 4> modules{
        &images, &devices, &logs, &settings};
    for (auto *module : modules) {
        if (!shell.registerModule(*module)) {
            if (splash) splash->close();
            QMessageBox::critical(nullptr, QStringLiteral("模块注册失败"),
                QStringLiteral("无法注册模块：%1").arg(module->moduleId()));
            return 2;
        }
    }
    if (!images.registered() || !devices.registered() ||
        !logs.registered() || !settings.registered()) {
        if (splash) splash->close();
        QMessageBox::critical(nullptr, QStringLiteral("模块注册失败"),
                              QStringLiteral("CTStudio 模块包含重复命令或面板 ID。"));
        return 2;
    }
    shell.setFrameworkSettingsCommandVisible(false);
    shell.setCloseHandler([&shell, takingSnapshot]() {
        const auto &preferences = ct::AppSettings::instance();
        if (!takingSnapshot && preferences.confirmExit() &&
            QMessageBox::question(shell.window(), QStringLiteral("退出 CTStudio"),
                QStringLiteral("确定退出 CTStudio？")) != QMessageBox::Yes)
            return false;
        if (!takingSnapshot && preferences.autoSaveLayoutOnClose()) {
            QString error;
            if (!shell.saveLayout(&error))
                QMessageBox::warning(shell.window(), QStringLiteral("布局保存失败"), error);
        }
        return true;
    });

    advanceSplash(70, QStringLiteral("正在恢复工作区布局与图像…"));
    shell.captureDefaultLayout();
    bool layoutRestored = false;
    QString restoreError;
    if (!takingSnapshot && !parser.isSet(noRestoreOption) &&
        ct::AppSettings::instance().restoreLayoutOnStartup() &&
        QFile::exists(shell.layoutFilePath())) {
        layoutRestored = shell.restoreLayout(&restoreError);
    }

    const auto positionalArgs = parser.positionalArguments();
    if (!positionalArgs.isEmpty()) {
        advanceSplash(88, QStringLiteral("正在打开命令行指定图像…"));
        for (const auto &path : positionalArgs) images.openFile(path);
    }

    advanceSplash(96, QStringLiteral("正在准备主界面…"));
    if (takingSnapshot || !ct::AppSettings::instance().maximizeOnStartup())
        shell.window()->show();
    else
        shell.window()->showMaximized();
    application.processEvents();
    if (!layoutRestored) {
        shell.applyInitialPanelSizes();
        shell.captureDefaultLayout();
    }
    if (splash) {
        splash->finish(shell.window(), true);
    }
    if (!restoreError.isEmpty()) {
        QMessageBox::warning(shell.window(), QStringLiteral("布局恢复失败"), restoreError);
    }
    if (takingSnapshot) {
        const int result = snapshot(shell, images, parser.value(snapshotOption));
        ct::NotificationManager::instance().shutdown();
        ct::logging::shutdown();
        return result;
    }
    const int result = application.exec();
    ct::NotificationManager::instance().shutdown();
    ct::logging::shutdown();
    return result;
}
