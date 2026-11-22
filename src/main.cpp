#include "AppSettings.h"
#include "Logging.h"
#include "MainWindow.h"
#include "NotificationManager.h"
#include "Theme.h"

#include <QApplication>
#include <QCommandLineOption>
#include <QCommandLineParser>
#include <QMessageLogContext>
#include <QStandardPaths>
#include <QString>
#include <QStringList>

#include <SARibbonBar.h>

#include <cstdlib>
#include <filesystem>

namespace {

void routeQtMessages(QtMsgType type, const QMessageLogContext &,
                     const QString &message) {
    const std::string text = message.toStdString();
    switch (type) {
    case QtDebugMsg:
        ct::logging::log(ct::logging::Level::Debug, "qt", text);
        break;
    case QtInfoMsg:
        ct::logging::log(ct::logging::Level::Info, "qt", text);
        break;
    case QtWarningMsg:
        ct::logging::log(ct::logging::Level::Warn, "qt", text);
        break;
    case QtCriticalMsg:
        ct::logging::log(ct::logging::Level::Error, "qt", text);
        break;
    case QtFatalMsg:
        ct::logging::log(ct::logging::Level::Critical, "qt", text);
        std::abort();
    }
}

} // namespace

int main(int argc, char *argv[]) {
    // QWindowKit/ADS create a few native child windows inside the frameless
    // main window. Without this attribute Qt creates native siblings that can
    // clip the custom frame and break title-bar dragging (QWK issue #32).
    QGuiApplication::setAttribute(Qt::AA_DontCreateNativeWidgetSiblings);
    SARibbonBar::initHighDpi();
    QApplication application(argc, argv);
    QApplication::setOrganizationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationName(QStringLiteral("CTStudio"));
    QApplication::setApplicationVersion(QStringLiteral("1.0.0"));

#ifdef SA_RIBBON_BAR_NO_EXPORT
    Q_INIT_RESOURCE(SARibbonResource);
#endif

    QString dataDirectory =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation);
    if (dataDirectory.isEmpty()) {
        dataDirectory =
            QStandardPaths::writableLocation(QStandardPaths::HomeLocation) +
            QStringLiteral("/.ctstudio");
    }
    const auto logDirectory = std::filesystem::path(dataDirectory.toStdWString()) /
                              std::filesystem::path(L"logs");
    ct::logging::pruneOldFiles(logDirectory, "CTStudio",
                               ct::AppSettings::instance().logRetentionDays());
    ct::logging::initialize(
        logDirectory,
        "CTStudio", true);
    qInstallMessageHandler(routeQtMessages);
    ct::logging::info("app", "CTStudio 启动，数据目录={}",
                      dataDirectory.toStdString());

    ct::theme::apply(application);

    QCommandLineParser parser;
    parser.setApplicationDescription(
        QStringLiteral("CTStudio 多图像停靠工作区（SARibbon + Qt ADS + spdlog）"));
    parser.addHelpOption();
    parser.addVersionOption();
    QCommandLineOption snapshotOption(
        QStringLiteral("ui-snapshot"),
        QStringLiteral("执行多图像窗口验收流程并把 PNG 快照写入目录后退出。"),
        QStringLiteral("dir"));
    QCommandLineOption noRestoreOption(
        QStringLiteral("no-restore"),
        QStringLiteral("启动时不恢复上次自动保存的工作区布局。"));
    parser.addOption(snapshotOption);
    parser.addOption(noRestoreOption);
    parser.addPositionalArgument(
        QStringLiteral("images"),
        QStringLiteral("启动时打开的图像文件。"), QStringLiteral("[images...]"));
    parser.process(application);

    const bool snapshot = parser.isSet(snapshotOption);
    const bool restoreLayout =
        !snapshot && !parser.isSet(noRestoreOption) &&
        ct::AppSettings::instance().restoreLayoutOnStartup();
    ct::MainWindow window(nullptr, restoreLayout, !snapshot);
    if (snapshot || !ct::AppSettings::instance().maximizeOnStartup()) {
        window.show();
    } else {
        window.showMaximized();
    }
    QApplication::processEvents();

    if (snapshot) {
        const int result = window.runUiSnapshot(parser.value(snapshotOption));
        ct::NotificationManager::instance().shutdown();
        ct::logging::shutdown();
        return result;
    }

    const QStringList images = parser.positionalArguments();
    if (!images.isEmpty()) {
        window.openImagePaths(images);
    }

    const int result = application.exec();
    ct::NotificationManager::instance().shutdown();
    ct::logging::shutdown();
    return result;
}
