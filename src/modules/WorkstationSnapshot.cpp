#include "WorkstationModule.h"
#include "StationReceiver.h"
#include "ui/dialogs/WorkstationSettingsPage.h"
#include "ui/dialogs/HelicalReconStudio.h"
#include "ui/dialogs/StationRecipeDialog.h"
#include "ui/layouts/WorkspaceLayout.h"
#include "ui/theme/ThemeManager.h"
#include <workbench/CommandRegistry.h>
#include <QApplication>
#include <QComboBox>
#include <QDialogButtonBox>
#include <QDir>
#include <QJsonArray>
#include <QImage>
#include <QJsonObject>
#include <QPushButton>
#include <QTableWidget>
#include <QTemporaryDir>

namespace ct::station {
int snapshotWorkstation(QApplication &app,const QString &directory,bool online) {
    QTemporaryDir isolated;
    if (!isolated.isValid() || directory.isEmpty() || !QDir().mkpath(directory)) return 2;
    WorkstationSettings s;
    s.mode=WorkstationMode::Reconstruction;
    if (online) {
        s.receiverConfig=isolated.filePath("receiver.json");
        if (!QDir().mkpath(isolated.filePath("source")) ||
            !saveJson(s.receiverConfig,{{"schemaVersion",1},{"source",isolated.filePath("source")},
                                        {"archive",isolated.filePath("archive")}})) return 11;
    }
    app.setQuitOnLastWindowClosed(false);
    return reconstructionDesktop(app,isolated.path(),s,{},true,directory);
}

int captureStationHome(QApplication &app,workbench::WorkbenchShell &shell,
                       const WorkstationSettings &settings,const QString &directory) {
    if (directory.isEmpty() || !QDir().mkpath(directory)) return 2;
    const bool acquisition=settings.mode==WorkstationMode::Acquisition;
    const bool single=settings.mode==WorkstationMode::Single;
    auto *window=shell.window();
    auto *scan=window->findChild<QPushButton *>("stationScan");
    auto *recon=window->findChild<QPushButton *>("stationRecon");
    if (bool(scan)!=(acquisition || single) || bool(recon)==acquisition ||
        !window->findChild<QPushButton *>("stationSettings")) return 14;
    if (acquisition) {
        scan->click();
        app.processEvents();
        auto *trajectory=window->findChild<QComboBox *>("StepTrajectory");
        if (!trajectory || !trajectory->isVisible() || trajectory->count()!=3) return 20;
    }
    ui::WorkstationSettingsPage page(settings,window);
    auto *actions=page.findChild<QDialogButtonBox *>();
    if (!actions || !actions->button(QDialogButtonBox::Save)->isEnabled()) return 15;
    for (int i=0;i<4;++i) {
        ui::ThemeManager::instance().applyAppearance(i);
        window->resize(i%2?1200:1440,i%2?760:900);
        app.processEvents();
        const auto base=QDir(directory).filePath(QString::number(i));
        app.processEvents();
        if (!window->grab().save(base+"-home.png")) return 16;
        for (auto *button:{scan,recon}) {
            if (button && (!button->isVisible() || !button->visibleRegion().contains(button->rect().center())))
                return 18;
        }
        page.show();
        app.processEvents();
        if (!page.grab().save(base+"-settings.png")) return 17;
        page.hide();
    }
    if (recon) {
        recon->click();
        app.processEvents();
        auto *studio=findHelicalReconStudio(window);
        if (!studio || !studio->isVisible() ||
            !studio->grab().save(QDir(directory).filePath("studio.png"))) return 19;
        for (int i=0;i<4;++i) {
            ui::ThemeManager::instance().applyAppearance(i);
            studio->resize(i%2?960:1400,i%2?640:860);
            app.processEvents();
            if (!studio->grab().save(QDir(directory).filePath(QString::number(i)+"-studio.png"))) return 21;
        }
        studio->close();
    }
    return 0;
}

int captureStationWindows(QApplication &app,workbench::WorkbenchShell &shell,WorkstationModule &module,
                          const WorkstationSettings &settings,const QString &directory) {
    if (shell.commands().action("ct.acq.beamoff") || !shell.commands().action("ct.recon.helical") ||
        !shell.commands().action("ct.station.settings") || !shell.commands().action("ct.station.progress"))
        return 3;
    auto *window=shell.window();
    window->resize(1300,850);
    ui::WorkspaceLayout::presentMainWindow(shell,true);
    shell.applyInitialPanelSizes();
    applyDefaultStationPanels(shell,settings);
    if (!settings.receives()) return captureStationHome(app,shell,settings,directory);
    const auto row=[](QString id,int received,int processed,QString state,int slices) {
        return QJsonObject{{"id",id},{"committed",received},{"processed",processed},{"state",state},
                           {"planned",1200},{"slices",slices}};
    };
    QJsonObject summary{{"heartbeat","1"},{"online",true},{"sourceAvailable",true},
        {"jobs",QJsonArray{row("run-1798248719000-0003",780,744,"Processing",0),
                           row("run-1798248219000-0002",1200,480,"Paused",0),
                           row("run-1798247919000-0001",1200,1200,"Completed",512)}}};
    module.renderPreview(summary);
    summary["heartbeat"]="2";
    module.renderPreview(summary);
    app.processEvents();
    const auto panel=window->findChild<QWidget *>("stationProgress");
    auto *table=window->findChild<QTableWidget *>("stationJobs");
    if (!panel || !table || !panel->isVisible() || table->rowCount()!=3) return 4;
    auto example=settings;
    example.receiverConfig=QStringLiteral("D:/CTConfig/receiver.json");
    ui::WorkstationSettingsPage page(example,window);
    auto *mode=page.findChild<QComboBox *>("stationMode");
    auto *actions=page.findChild<QDialogButtonBox *>();
    if (!mode || !actions) return 5;
    for (int i=0;i<4;++i) {
        ui::ThemeManager::instance().applyAppearance(i);
        window->resize(i%2?1200:1440,i%2?760:900);
        shell.setCurrentPageById(i%2?"page.settings":"page.file");
        app.processEvents();
        const auto base=QDir(directory).filePath(QString::number(i));
        if (!window->grab().save(base+"-desktop.png") || !panel->grab().save(base+"-panel.png")) return 6;
        mode->setCurrentIndex(i%3);
        page.show();
        app.processEvents();
        if (!actions->button(QDialogButtonBox::Save)->isEnabled() ||
            !page.grab().save(base+"-settings.png")) return 7;
        page.hide();
    }
    ui::StationRecipeDialog recipe({{"scanRecipeId","recipe-default"},{"baseReconRecipeVersion",2},{"volumeMm",QJsonArray{-5,5,-5,5,-2,2}},
        {"history",QJsonArray{QJsonObject{{"time","2026-12-27 16:30:00"},{"output","Volume-6245a0ca"},
             {"params",QJsonObject{{"filter",2},{"ring",false},{"radius",7},{"strength",0.7},{"quadratic",0.12}}}}}},
        {"params",QJsonObject{{"filter",0},{"ring",true},{"radius",11},{"strength",0.5},{"quadratic",0}}}},window);
    recipe.show();
    app.processEvents();
    if (!recipe.grab().save(QDir(directory).filePath("recipe.png"))) return 10;
    auto *rerun=recipe.findChild<QPushButton *>("stationRecompute");
    if (!rerun || !rerun->isEnabled() || !rerun->isVisible()) return 22;
    auto *history=recipe.findChild<QComboBox *>("stationRecipeHistory");
    if (!history || !history->isVisible() || history->count()!=2) return 24;
    history->setCurrentIndex(1);
    app.processEvents();
    if (!recipe.grab().save(QDir(directory).filePath("recipe-revision.png"))) return 25;
    rerun->click();
    if (!recipe.recompute() || recipe.params()["filter"].toInt(-1)!=2) return 23;
    const auto fixture=QDir(directory).filePath("trial.png");
    if (QFileInfo::exists(fixture)) {
        module.showPreviewFixture(QImage(fixture));
        app.processEvents();
        auto *trial=window->findChild<QDialog *>("stationTrialSlice");
        if (!trial || !trial->isVisible()) return 8;
        if (!trial->grab().save(QDir(directory).filePath("trial-dialog.png"))) return 9;
        trial->hide();
    }
    return 0;
}
} // namespace ct::station
