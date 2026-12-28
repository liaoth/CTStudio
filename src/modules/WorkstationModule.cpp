#include "WorkstationModule.h"
#include "StationReceiver.h"
#include "StationRecipeSync.h"
#include "ui/dialogs/StationRecipeDialog.h"
#include "AppSettings.h"
#include "Logging.h"
#include "ModuleHelpers.h"
#include "diagnostics/DiagnosticRegistry.h"
#include "i18n/TranslatorLoader.h"
#include "security/UserAuthService.h"
#include "ui/components/UiPrimitives.h"
#include "ui/components/EmptyWorkspaceGuideWidget.h"
#include <workbench/CommandRegistry.h>
#include "ui/dialogs/LoginDialog.h"
#include "ui/dialogs/WorkstationSettingsPage.h"
#include <QAction>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QDir>
#include <QDialog>
#include <QPointer>
#include <QElapsedTimer>
#include <QHeaderView>
#include <QJsonArray>
#include <QJsonDocument>
#include <QLabel>
#include <QMessageBox>
#include <QMenu>
#include <QRegularExpression>
#include <QScopeGuard>
#include <QTableWidget>
#include <QTimer>
#include <QUrl>
#include <QVBoxLayout>
#include <future>

namespace ct::station {
namespace {
QString stateLabel(const QString &state) {
    if (state=="Receiving") return i18n::tr("Receiving");
    if (state=="Archived") return i18n::tr("Archived");
    if (state=="Processing") return i18n::tr("Reconstructing");
    if (state=="Completed") return i18n::tr("Completed");
    if (state=="Paused") return i18n::tr("Paused");
    if (state=="WaitingForCalibration") return i18n::tr("Waiting for calibration");
    if (state=="Incomplete") return i18n::tr("Incomplete scan");
    if (state=="TransferError") return i18n::tr("Transfer error");
    if (state=="Stopped") return i18n::tr("Stopped");
    return i18n::tr("Check reconstruction");
}
QString modeName(WorkstationMode mode) {
    if (mode==WorkstationMode::Acquisition && QCoreApplication::instance()->property("stationSimulation").toBool())
        return i18n::tr("Acquisition workstation (simulation)");
    if (mode==WorkstationMode::Acquisition) return i18n::tr("Acquisition workstation");
    if (mode==WorkstationMode::Reconstruction) return i18n::tr("Reconstruction workstation");
    return i18n::tr("Single computer");
}
QString countText(int count,int total) {
    if (total<=0) return QStringLiteral("—");
    return i18n::tr("%1 / %2  (%3%)").arg(count).arg(total).arg(100LL*count/total);
}
template<class T> bool ready(std::future<T> &job) {
    return job.valid() && job.wait_for(std::chrono::seconds(0))==std::future_status::ready;
}
}

struct WorkstationModule::State {
    workbench::WorkbenchShell &shell;
    security::UserAuthService &auth;
    WorkstationSettings settings;
    QString file;
    bool preview;
    bool ok=true,closing=false;
    PreviewBuffer buffer;
    QPointer<QDialog> previewDialog;
    QLabel *previewInfo=nullptr,*previewImage=nullptr;
    QPushButton *view=nullptr;
    qint64 shown=0;
    std::atomic_bool cancel{false};
    std::future<int> receiver;
    std::future<QPair<QString,QJsonObject>> reader;
    QTimer timer;
    std::function<QString()> projectRoot;
    std::future<QJsonObject> pendingEdit;
    std::future<bool> pendingWrite;
    std::shared_ptr<ComputeControl> revision;
    std::future<RevisionResult> revisionWork;
    QString revisionRun;
    bool idle() const {
        return !receiver.valid() && !reader.valid() && !pendingEdit.valid() && !pendingWrite.valid() && !revisionWork.valid();
    }
    void stop() {
        cancel=true;
        if (revision) revision->cancel=true;
    }
    bool editing=false;
    QPushButton *editRecipe=nullptr;
    std::function<void()> close;
    QTableWidget *table=nullptr;
    QLabel *status=nullptr,*empty=nullptr;
    QPushButton *open=nullptr;
    QString archive,heartbeat;
    bool confirmed=false;
    QElapsedTimer lastChange;
    std::unique_ptr<diag::ScopedDiagnosticProvider> diagnostics;

    State(workbench::WorkbenchShell &w,security::UserAuthService &a,WorkstationSettings s,QString path,bool demo)
        :shell(w),auth(a),settings(std::move(s)),file(std::move(path)),preview(demo) {}
    void configure() {
        if (closing) return;
        auto *parent=shell.window();
        if (QCoreApplication::instance()->property("stationSimulation").toBool()) {
            QMessageBox::information(parent,i18n::tr("Workstation settings"),
                i18n::tr("This is a temporary simulation. Open CTStudio normally to change the startup mode."));
            return;
        }
        const auto canEdit=[this]{
            return !auth.isLocked() && auth.hasPermission(security::Permission::ManageSecurityPolicy);
        };
        const auto logout=qScopeGuard([this]{
            if (settings.mode==WorkstationMode::Reconstruction) auth.logout();
        });
        if (!canEdit()) {
            ui::LoginDialog login(&auth,false,parent);
            if (login.exec()!=QDialog::Accepted) return;
            if (!canEdit()) {
                QMessageBox::warning(parent,i18n::tr("Workstation settings"),i18n::tr("Sign in as an administrator to change the workstation mode."));
                return;
            }
        }
        WorkstationSettings pending;
        if (!loadDeployment(file,pending)) {
            QMessageBox::warning(parent,i18n::tr("Workstation settings"),i18n::tr("Invalid workstation file. Restore the original file before continuing."));
            return;
        }
        if (QCoreApplication::instance()->property("offlineStationView").toBool())
            pending.mode=WorkstationMode::Reconstruction;
        ui::WorkstationSettingsPage page(pending,parent);
        if (page.exec()!=QDialog::Accepted || closing) return;
        if (!canEdit() || !saveDeployment(file,page.selection())) {
            QMessageBox::warning(parent,i18n::tr("Workstation settings"),i18n::tr("Could not save settings. Check administrator access and folder permissions."));
            return;
        }
        logging::log(logging::Level::Info,"CT.Station","Administrator scheduled workstation mode="
                     +std::to_string(int(page.selection().mode)));
        shell.showStatusMessage(i18n::tr("Changes take effect after restarting CTStudio."),false,8000);
    }

    void updateRecipeButton() {
        if (!editRecipe) return;
        if (revision) {
            editRecipe->setText(revision->cancel?i18n::tr("Stopping..."):i18n::tr("Stop recomputation"));
            editRecipe->setToolTip(revisionRun);
            editRecipe->setEnabled(!closing && !revision->cancel);
            return;
        }
        editRecipe->setText(i18n::tr("Reconstruction recipe"));
        editRecipe->setToolTip(QString());
        const auto *item=table->item(table->currentRow(),0);
        const auto state=item?item->data(Qt::UserRole).toString():QString();
        editRecipe->setEnabled(!closing && !editing && !pendingEdit.valid() && !pendingWrite.valid() &&
            !archive.isEmpty() && !table->selectedItems().isEmpty() && state=="Completed");
    }
    void editBinding(QJsonObject binding) {
        if (binding.isEmpty()) {
            shell.showStatusMessage(i18n::tr("No editable recipe was recorded for this scan."),true,6000);
            return;
        }
        editing=true;
        const auto reset=qScopeGuard([this]{
            editing=false;
            updateRecipeButton();
            if (settings.mode==WorkstationMode::Reconstruction) auth.logout();
        });
        auto *parent=shell.window();
        auto allowed=[this]{return !auth.isLocked() && auth.hasPermission(security::Permission::EditRecipes);};
        if (!allowed()) {
            ui::LoginDialog login(&auth,false,parent);
            if (login.exec()!=QDialog::Accepted || !allowed()) return;
        }
        ui::StationRecipeDialog dialog(binding,parent);
        if (dialog.exec()!=QDialog::Accepted || closing || !allowed()) return;
        binding.remove("history");
        if (dialog.recompute()) {
            revision=std::make_shared<ComputeControl>();
            revisionRun=binding["sourceRunId"].toString();
            revisionWork=std::async(std::launch::async,[root=archive,binding,params=dialog.params(),control=revision]{
                try { return reconstructRevision(root,binding,params,*control); }
                catch (...) { return RevisionResult{"ComputationException",{}}; }
            });
            updateRecipeButton();
            return;
        }
        if (binding["syncSubmitted"].toBool()) return;
        const auto patch=createPatch(binding,dialog.params());
        pendingWrite=std::async(std::launch::async,publishPatch,archive,patch);
    }
    void refreshPreview() {
        const auto frame=buffer.latest();
        if (!view || frame.pixels.isNull()) return;
        view->setEnabled(true);
        if (!previewDialog || !previewDialog->isVisible() || shown==frame.pixels.cacheKey()) return;
        shown=frame.pixels.cacheKey();
        previewInfo->setText(i18n::tr("%1   ·   %2 projections   ·   Z %3 mm   ·   Center %4 px")
            .arg(frame.runId).arg(frame.views).arg(frame.zMm,0,'f',2).arg(frame.centerPx,0,'f',2));
        previewImage->setPixmap(QPixmap::fromImage(frame.pixels).scaled(previewImage->size(),
            Qt::KeepAspectRatio,Qt::SmoothTransformation));
    }
    void showPreview() {
        if (!previewDialog) {
            previewDialog=new QDialog(shell.window());
            previewDialog->setObjectName("stationTrialSlice");
            previewDialog->setWindowTitle(i18n::tr("Latest trial slice"));
            auto *layout=new QVBoxLayout(previewDialog);
            ui::bindStandardLayout(layout);
            previewInfo=new QLabel(previewDialog);
            previewInfo->setAlignment(Qt::AlignCenter);
            previewInfo->setWordWrap(true);
            layout->addWidget(previewInfo);
            previewImage=new QLabel(previewDialog);
            previewImage->setAlignment(Qt::AlignCenter);
            previewImage->setSizePolicy(QSizePolicy::Ignored,QSizePolicy::Ignored);
            layout->addWidget(previewImage,1);
            auto *note=new QLabel(i18n::tr("Trial only. Use the verified output folder for official slices."),previewDialog);
            note->setWordWrap(true);
            layout->addWidget(note);
            const int side=previewDialog->fontMetrics().height()*31;
            previewDialog->resize(side,side+previewDialog->fontMetrics().height()*5);
            connect(&timer,&QTimer::timeout,previewDialog,[this]{
                if (!previewDialog->isVisible()) return;
                const auto pixels=buffer.latest().pixels;
                if (!pixels.isNull() && pixels.size().scaled(previewImage->size(),Qt::KeepAspectRatio)!=
                    previewImage->pixmap().size()) shown=0;
            });
        }
        previewDialog->show();
        previewDialog->raise();
        shown=0;
        refreshPreview();
    }
    QWidget *makePanel(WorkstationModule *owner) {
        auto *body=new QWidget;
        body->setObjectName("stationProgress");
        auto *layout=new QVBoxLayout(body);
        ui::bindStandardLayout(layout);
        auto *row=new QHBoxLayout;
        ui::bindStandardLayout(row,false);
        auto *title=new QLabel(modeName(settings.mode),body);
        title->setProperty("role","sectionTitle");
        row->addWidget(title);
        status=new QLabel(i18n::tr("Checking receiver..."),body);
        status->setObjectName("receiverStatus");
        status->setWordWrap(true);
        row->addWidget(status,1);
        const bool acquisition=settings.mode==WorkstationMode::Acquisition;
        if (!settings.tracksProgress()) {
            status->setText(acquisition?i18n::tr("Local capture"):i18n::tr("Offline reconstruction"));
            layout->addLayout(row);
            auto *note=new QLabel(QCoreApplication::instance()->property("stationSimulation").toBool()?
                i18n::tr("Simulation only. This temporary project is removed on exit. No automatic device connection."):acquisition?
                i18n::tr("Scans are saved locally. Set a shared archive in Workstation settings to follow remote progress."):
                i18n::tr("Automatic reception is off. Open CT Reconstruction to work with local projections."),body);
            note->setAlignment(Qt::AlignCenter);
            note->setWordWrap(true);
            layout->addWidget(note,1);
            return body;
        }
        if (!acquisition) {
            view=new QPushButton(i18n::tr("Latest trial slice"),body);
            view->setEnabled(false);
            view->setAutoDefault(false);
            connect(view,&QPushButton::clicked,owner,[this]{showPreview();});
            row->addWidget(view);
            editRecipe=new QPushButton(i18n::tr("Reconstruction recipe"),body);
            editRecipe->setEnabled(false);
            editRecipe->setAutoDefault(false);
            connect(editRecipe,&QPushButton::clicked,owner,[this]{
                if (revision) {
                    revision->cancel=true;
                    updateRecipeButton();
                    return;
                }
                const auto *item=table->item(table->currentRow(),0);
                if (!item || pendingEdit.valid() || pendingWrite.valid()) return;
                pendingEdit=std::async(std::launch::async,editableRecipe,archive,item->text());
                updateRecipeButton();
            });
            row->addWidget(editRecipe);
            open=new QPushButton(i18n::tr("Open scan folder"),body);
            open->setAutoDefault(false);
            open->setEnabled(false);
            row->addWidget(open);
            connect(open,&QPushButton::clicked,owner,[this] {
                const auto *item=table->item(table->currentRow(),0);
                if (item && !archive.isEmpty() && QRegularExpression("^run-[0-9]+-[0-9]+$").match(item->text()).hasMatch())
                    QDesktopServices::openUrl(QUrl::fromLocalFile(QDir(archive).filePath(item->text())));
            });
        }
        layout->addLayout(row);
        QStringList columns{i18n::tr("Scan ID"),i18n::tr("Projections received"),
            i18n::tr("Reconstruction progress"),i18n::tr("Status")};
        if (!acquisition) columns.append(i18n::tr("Slices"));
        columns.append(i18n::tr("Recipe sync"));
        table=ui::createStandardTable(columns,body);
        table->setObjectName("stationJobs");
        table->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
        table->horizontalHeader()->setMinimumSectionSize(table->fontMetrics().horizontalAdvance("0000000000000000"));
        table->horizontalHeader()->setSectionResizeMode(0,QHeaderView::ResizeToContents);
        table->setSortingEnabled(false);
        table->hide();
        layout->addWidget(table,1);
        empty=new QLabel(i18n::tr("Waiting for committed projections"),body);
        empty->setAlignment(Qt::AlignCenter);
        empty->setWordWrap(true);
        layout->addWidget(empty,1);
        if (open) connect(table,&QTableWidget::itemSelectionChanged,owner,[this] {
            open->setEnabled(!archive.isEmpty() && !table->selectedItems().isEmpty());
            updateRecipeButton();
        });
        return body;
    }

    void show(const QJsonObject &data) {
        const auto token=data["heartbeat"].toString();
        if (!token.isEmpty() && token!=heartbeat) {
            confirmed=!heartbeat.isEmpty();
            lastChange.restart();
            heartbeat=token;
        }
        if (data.isEmpty() || !data["online"].toBool()) {
            status->setText(i18n::tr("Receiver offline"));
            confirmed=false;
            heartbeat.clear();
        } else if (!confirmed) {
            status->setText(i18n::tr("Checking receiver..."));
        } else if (data["syncError"].toBool()) {
            status->setText(i18n::tr("Recipe sync failed. Check permissions and the source version."));
        } else if (data["transferErrors"].toInt()>0) {
            status->setText(i18n::tr("Transfer errors: %1").arg(data["transferErrors"].toInt()));
        } else if (!data["sourceAvailable"].toBool()) {
            status->setText(i18n::tr("Capture folder unavailable. Retrying..."));
        } else status->setText(i18n::tr("Connected"));
        const auto rows=data["jobs"].toArray();
        if (data.isEmpty()) return;
        const auto *selected=table->item(table->currentRow(),0);
        const auto previous=selected?selected->text():QString();
        int selectedRow=-1;
        table->setRowCount(int(rows.size()));
        for (int i=0;i<rows.size();++i) {
            const auto r=rows[i].toObject();
            const auto id=r["id"].toString();
            if (id==previous) selectedRow=i;
            const auto total=r["planned"].toInt();
            const auto state=r["state"].toString();
            ui::setCellTextIfChanged(table,i,0,id);
            ui::setCellTextIfChanged(table,i,1,countText(r["committed"].toInt(),total));
            const bool revising=revision && revisionRun==id;
            const int processed=revising?revision->processed.load():r["processed"].toInt();
            ui::setCellTextIfChanged(table,i,2,!revising && state=="Completed"?countText(total,total):
                processed>0?countText(processed,total):QStringLiteral("—"));
            ui::setCellTextIfChanged(table,i,3,revising
                ? (revision->parked?i18n::tr("Paused"):i18n::tr("Recomputing"))
                : stateLabel(state));
            if (open) ui::setCellTextIfChanged(table,i,4,revising?QStringLiteral("—"):QString::number(r["slices"].toInt()));
            const auto sync=r["sync"].toString();
            table->item(i,0)->setData(Qt::UserRole,state);
            ui::setCellTextIfChanged(table,i,open?5:4,sync=="Applied"?i18n::tr("Synchronized"):
                sync=="Conflict"?i18n::tr("Version conflict"):sync=="Pending"?
                i18n::tr("Awaiting confirmation"):QStringLiteral("—"));
        }
        if (selectedRow>=0 && selectedRow!=table->currentRow()) table->selectRow(selectedRow);
        if (selectedRow<0) table->clearSelection();
        updateRecipeButton();
        table->setVisible(!rows.isEmpty());
        empty->setVisible(rows.isEmpty());
    }

    void tick() {
        if (!closing) refreshPreview();
        if (ready(pendingEdit)) {
            auto binding=pendingEdit.get();
            if (!closing) editBinding(binding);
        }
        if (ready(revisionWork)) {
            const auto result=revisionWork.get();
            revision.reset();
            if (!closing) {
                const auto message=result.error.isEmpty()
                    ? i18n::tr("New volume saved in %1 / %2").arg(revisionRun,result.output)
                    : result.error=="Stopped" ? i18n::tr("Canceled")
                    : i18n::tr("Recomputation failed (%1). The original volume was kept.").arg(result.error);
                shell.showStatusMessage(message,!result.error.isEmpty() && result.error!="Stopped",12000);
                updateRecipeButton();
            }
        }
        if (ready(pendingWrite)) {
            const bool saved=pendingWrite.get();
            if (!closing) shell.showStatusMessage(saved?i18n::tr("Awaiting confirmation"):
                i18n::tr("Recipe sync failed. Check permissions and the source version."),!saved,6000);
        }
        if (ready(receiver)) {
            const int rc=receiver.get();
            if (!closing) {
                status->setText(i18n::tr("Receiver stopped (code %1)").arg(rc));
                empty->setText(i18n::tr("Check the receiver file, archive lock and stop.request, then restart."));
            }
        }
        if (ready(reader)) {
            const auto result=reader.get();
            archive=result.first;
            if (!closing && (!settings.receives() || receiver.valid())) show(result.second);
        }
        if (closing) {
            if (idle()) {
                timer.stop();
                auto done=std::move(close);
                if (done) QTimer::singleShot(0,&timer,std::move(done));
            }
            return;
        }
        if (settings.receives() && !receiver.valid()) return;
        if (lastChange.isValid() && lastChange.elapsed()>10000)
            status->setText(i18n::tr("Progress stale. Reconnecting..."));
        if (reader.valid() || editing) return;
        const auto root=AppSettings::instance().captureOptions().root;
        const auto project=projectRoot?projectRoot():QString();
        reader=std::async(std::launch::async,[s=settings,root,project]{
            const auto cfg=desktopConfig(s,root);
            const auto path=s.receives()?cfg["archive"].toString():s.progressRoot;
            auto data=readProgress(path);
            const auto source=s.receives()?cfg["source"].toString():root;
            if (!project.isEmpty() && !pullPatches(path,source,project) && !data.isEmpty())
                data["syncError"]=true;
            auto jobs=data["jobs"].toArray();
            for (int i=0;i<jobs.size();++i) {
                auto row=jobs[i].toObject();
                if (row["state"]!="Completed") continue;
                row["sync"]=readAcknowledgement(path,source,row["id"].toString());
                jobs[i]=row;
            }
            if (!data.isEmpty()) data["jobs"]=jobs;
            return qMakePair(path,data);
        });
    }
};

WorkstationModule::WorkstationModule(workbench::WorkbenchShell &w,security::UserAuthService &a,
                                     WorkstationSettings s,QString path,bool preview)
    :d(std::make_unique<State>(w,a,std::move(s),std::move(path),preview)) {}
WorkstationModule::~WorkstationModule() { d->stop(); }
bool WorkstationModule::registered() const { return d->ok; }

void applyDefaultStationPanels(workbench::WorkbenchShell &shell,const WorkstationSettings &s) {
    if (s.mode!=WorkstationMode::Single) shell.setPanelVisible("panel.files",false);
    if (s.mode==WorkstationMode::Acquisition) {
        if (!s.tracksProgress())
            for (const auto *id:{"panel.log","panel.tasks","panel.saves","panel.alarms"})
                shell.setPanelVisible(id,false);
        shell.showPanel("panel.scan");
    }
    if (s.tracksProgress()) shell.showPanel("panel.station");
    else if (s.mode!=WorkstationMode::Single) shell.setPanelVisible("panel.station",false);
}

void WorkstationModule::registerWith(workbench::WorkbenchContext &context) {
    auto *action=detail::makeModuleAction(d->shell.window(),i18n::tr("Workstation settings"),"settings");
    connect(action,&QAction::triggered,this,[this]{d->configure();});
    d->ok=context.addCommand("ct.station.settings",action,{i18n::tr("Settings"),i18n::tr("Workstation"),
        workbench::CommandSize::Large,{},QString::fromLatin1(pages::kSettings)});
    if (d->settings.mode==WorkstationMode::Acquisition) {
        auto *alarms=detail::makeModuleAction(d->shell.window(),i18n::tr("Device Alarms"),"warning");
        connect(alarms,&QAction::triggered,this,[this]{d->shell.showPanel("panel.alarms");});
        d->ok &= context.addCommand("ct.station.alarms",alarms,{i18n::tr("Acquisition"),i18n::tr("Safety & Status"),
            workbench::CommandSize::Small,{},QString::fromLatin1(pages::kDevice)});
    }
    if (d->settings.mode!=WorkstationMode::Single || d->settings.receives()) {
        d->ok &= context.addPanel("panel.station",i18n::tr("Scan progress"),d->makePanel(this),
            {workbench::DockLocation::Bottom,"activity",580,230});
        auto *progress=detail::makeModuleAction(d->shell.window(),i18n::tr("Scan progress"),"scan_dash");
        connect(progress,&QAction::triggered,this,[this]{d->shell.showPanel("panel.station");});
        d->ok &= context.addCommand("ct.station.progress",progress,{i18n::tr("File"),i18n::tr("Workstation"),
            workbench::CommandSize::Large,{},QString::fromLatin1(pages::kFile)});
    }
    if (auto *guide=dynamic_cast<EmptyWorkspaceGuideWidget *>(d->shell.emptyWorkspaceWidget())) {
        const auto mode=d->settings.mode;
        const bool simulation=QCoreApplication::instance()->property("stationSimulation").toBool();
        if (mode!=WorkstationMode::Single) {
            const bool recon=mode==WorkstationMode::Reconstruction;
            const auto hint=simulation?i18n::tr("Temporary project · cleared on exit"):
                d->settings.tracksProgress()?i18n::tr("Scan progress"):
                recon?i18n::tr("Offline reconstruction"):i18n::tr("Local capture");
            guide->setIntroduction(modeName(mode),hint,recon);
        }
        if (mode!=WorkstationMode::Reconstruction) {
            auto *scan=guide->addShortcut(i18n::tr("Scan Recipe"),"scan_dash","stationScan");
            connect(scan,&QPushButton::clicked,this,[this]{d->shell.showPanel("panel.scan");});
        }
        if (mode!=WorkstationMode::Acquisition) {
            auto *recon=guide->addShortcut(i18n::tr("CT Reconstruction"),"image","stationRecon");
            connect(recon,&QPushButton::clicked,this,[this]{d->shell.commands().execute("ct.recon.helical");});
        }
        if (mode==WorkstationMode::Acquisition) {
            auto *activity=guide->addShortcut(i18n::tr("Activity"),"document_bullet_list","stationActivity");
            auto *menu=new QMenu(activity);
            const auto panel=[this,menu](const QString &text,const QString &id) {
                menu->addAction(text,this,[this,id]{d->shell.showPanel(id);});
            };
            panel(i18n::tr("Device Alarms"),"panel.alarms");
            panel(i18n::tr("Acquisition Log"),"panel.log");
            panel(i18n::tr("Save Queue"),"panel.saves");
            panel(i18n::tr("Task Queue"),"panel.tasks");
            panel(i18n::tr("Scan progress"),"panel.station");
            activity->setMenu(menu);
        }
        auto *setup=guide->addShortcut(i18n::tr("Workstation settings"),"settings","stationSettings");
        connect(setup,&QPushButton::clicked,action,&QAction::trigger);
    }
    d->diagnostics=std::make_unique<diag::ScopedDiagnosticProvider>("ct.workstation",[s=d->settings]{
        const QJsonObject summary{{"schemaVersion",1},{"mode",int(s.mode)},{"receiver",s.receives()},
                                  {"localCache",s.retainsCache()}};
        return std::vector<diag::DiagnosticAttachment>{{"station/workstation.json",QJsonDocument(summary).toJson()}};
    });
}

void WorkstationModule::renderPreview(const QJsonObject &data) {
    if (d->preview && d->table) d->show(data);
}

void WorkstationModule::showPreviewFixture(const QImage &pixels) {
    if (d->preview && d->view && !pixels.isNull()) {
        d->buffer.submit({pixels,"run-1798248719000-0003",32,0,47.5});
        d->showPreview();
    }
}

void WorkstationModule::start(std::function<QString()> projectRoot) {
    d->projectRoot=std::move(projectRoot);
    if (!d->settings.tracksProgress() || !d->table) return;
    if (d->settings.receives()) {
        const auto root=AppSettings::instance().captureOptions().root;
        d->receiver=std::async(std::launch::async,[s=d->settings,root,state=d.get()] {
            return runDesktopReceiver(s,root,state->cancel,&state->buffer);
        });
    }
    connect(&d->timer,&QTimer::timeout,this,[this]{d->tick();});
    d->timer.start(1000);
    d->tick();
}

bool WorkstationModule::stopWhenIdle(std::function<void()> onReady) {
    if (d->idle()) return true;
    if (!d->closing) {
        d->closing=true;
        d->stop();
        d->close=std::move(onReady);
        d->timer.start(100);
        d->status->setText(i18n::tr("Stopping receiver..."));
    }
    return false;
}
} // namespace ct::station
