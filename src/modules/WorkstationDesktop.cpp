#include "WorkstationModule.h"
#include "StationReceiver.h"
#include "AppSettings.h"
#include "CtModules.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "imaging/ImageProcessingRuntime.h"
#include "security/UserAuthService.h"
#include "ui/layouts/WorkspaceLayout.h"
#include <workbench/Services.h>
#include <workbench/CommandRegistry.h>
#include <QApplication>
#include <QFile>
#include <QMenu>
#include <QSystemTrayIcon>
#include <QTimer>

namespace ct::station {
struct DesktopTray::State {
    workbench::WorkbenchShell &shell;
    std::unique_ptr<QMenu> menu;
    std::unique_ptr<QSystemTrayIcon> icon;
    explicit State(workbench::WorkbenchShell &s):shell(s) {}
};

DesktopTray::DesktopTray(workbench::WorkbenchShell &shell,ImageModule &images,bool enabled)
    :d(std::make_unique<State>(shell)) {
    const auto restore=[&shell] {
        if (auto *w=shell.window()) {
            w->show();
            if (w->isMinimized()) w->showNormal();
            w->raise();
            w->activateWindow();
        }
    };
    images.onQuitRequested=[this,&shell,restore] {
        explicitQuit=true;
        restore();
        if (auto *w=shell.window()) w->close();
    };
    if (!enabled || !QSystemTrayIcon::isSystemTrayAvailable()) return;
    d->icon=std::make_unique<QSystemTrayIcon>(shell.window()->windowIcon());
    d->icon->setToolTip(i18n::tr("CTStudio Industrial X-Ray & CT Workstation"));
    d->menu=std::make_unique<QMenu>();
    d->menu->addAction(i18n::tr("Show Main Window"),restore);
    d->menu->addAction(i18n::tr("Hide to Tray"),[&shell]{shell.window()->hide();});
    d->menu->addSeparator();
    d->menu->addAction(i18n::tr("Exit Application"),images.onQuitRequested);
    d->icon->setContextMenu(d->menu.get());
    QObject::connect(d->icon.get(),&QSystemTrayIcon::activated,shell.window(),
                     [restore](QSystemTrayIcon::ActivationReason reason) {
        if (reason==QSystemTrayIcon::Trigger || reason==QSystemTrayIcon::DoubleClick) restore();
    });
    d->icon->show();
    shell.notifications().setExternalTrayIcon(d->icon.get());
}
DesktopTray::~DesktopTray() { d->shell.notifications().setExternalTrayIcon(nullptr); }
QSystemTrayIcon *DesktopTray::icon() const { return d->icon.get(); }

// Deliberately no device runtime, hardware config, device plugin scan or auto-connect.
int reconstructionDesktop(QApplication &app,const QString &root,const WorkstationSettings &s,
                          const QStringList &paths,bool noRestore,const QString &preview) {
    security::UserAuthService auth((root+"/projects/security/users.json").toStdWString());
    auth.requireEngineeringAccounts();
    auto info=ui::WorkspaceLayout::createApplicationInfo();
    info.applicationId=layoutId(s.mode);
    workbench::WorkbenchShell shell(info);
    ui::WorkspaceLayout::bindShellThemeAndChrome(shell);
    ImageModule images(shell);
    SettingsModule settings(shell,nullptr);
    WorkstationModule station(shell,auth,s,root+"/workstation.json",!preview.isEmpty());
    if (!shell.registerModule(images) || !shell.registerModule(settings) || !shell.registerModule(station) ||
        !images.registered() || !settings.registered() || !station.registered()) return 2;
    shell.setFrameworkSettingsCommandVisible(false);
    applySavedShortcuts(shell.commands());
    if (!preview.isEmpty()) {
        const int rc=captureStationWindows(app,shell,station,s,preview);
        if (rc) return rc;
    }
    DesktopTray tray(shell,images,preview.isEmpty() && s.receives());
    bool closing=false,drained=false,done=false;
    const auto closeAgain=[&shell]{shell.window()->close();};
    shell.setCloseHandler([&]{
        if (done) return true;
        if (drained) {
            if (!station.stopWhenIdle(closeAgain)) return false;
            if (preview.isEmpty() && !app.property("offlineStationView").toBool() && AppSettings::instance().autoSaveLayoutOnClose()) {
                QString error;
                if (!shell.saveLayout(&error))
                    logging::log(logging::Level::Warn,"CT.Station","Failed to save reconstruction layout");
            }
            done=true;
            QTimer::singleShot(0,&app,&QCoreApplication::quit);
            return true;
        }
        if (closing) return false;
        if (!tray.explicitQuit && tray.icon() && tray.icon()->isVisible()) {
            shell.window()->hide();
            return false;
        }
        closing=true;
        shell.requestClosePrecheck(shell.documentIds(),workbench::DocumentCloseReason::ApplicationExit,
            [&](bool accepted){
                if (!accepted) { closing=false; tray.explicitQuit=false; return; }
                shell.window()->setEnabled(false);
                imaging::ImageProcessingRuntime::instance().beginShutdownAsync(shell.window(),[&]{
                    drained=true;
                    QTimer::singleShot(0,shell.window(),closeAgain);
                });
            });
        return false;
    });
    shell.captureDefaultLayout();
    bool restored=false;
    if (!noRestore && AppSettings::instance().restoreLayoutOnStartup() && QFile::exists(shell.layoutFilePath()))
        shell.restoreLayout([&restored](bool ok,const QString &){restored=ok;});
    for (const auto &path:paths) images.openFile(path);
    ui::WorkspaceLayout::presentMainWindow(shell);
    if (!restored) {
        shell.applyInitialPanelSizes();
        shell.captureDefaultLayout();
        applyDefaultStationPanels(shell,s);
    }
    station.start();
    if (preview.isEmpty() && app.property("offlineStationView").toBool() && paths.isEmpty())
        shell.commands().execute("ct.recon.helical");
    bool started=false;
    if (!preview.isEmpty()) {
        QTimer::singleShot(1800,shell.window(),[&]{
            started=s.receives()?readProgress(root+"/archive")["online"].toBool():!QFile::exists(root+"/archive/station.json");
            images.onQuitRequested();
        });
        QTimer::singleShot(15000,shell.window(),[&]{app.exit(12);});
    }
    const int result=app.exec();
    imaging::ImageProcessingRuntime::instance().shutdownBlocking();
    NotificationManager::instance().shutdown();
    if (!preview.isEmpty() && (!started || !done ||
        (s.receives() && readProgress(root+"/archive")["online"].toBool(true)))) return 13;
    return result;
}
} // namespace ct::station
