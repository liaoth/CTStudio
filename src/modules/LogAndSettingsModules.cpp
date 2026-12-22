#include "acquisition/ImageSaveService.h"
#include "CtModules.h"
#include "modules/ModuleHelpers.h"

#include "AppSettings.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "i18n/TranslatorLoader.h"
#include "ui/components/LogPanel.h"
#include "ui/components/StatusPanels.h"
#include "ui/dialogs/SettingsDialog.h"
#include "ui/dialogs/UserManualDialog.h"
#include "ui/windows/ImageWindow.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDesktopServices>
#include <QJsonDocument>
#include <QJsonObject>
#include <QKeySequence>
#include <QLabel>
#include <QSet>
#include <QTimer>
#include <QUrl>

namespace ct {

using workbench::CommandSize;
using workbench::DockLocation;

QWidget *makeSaveQueuePanel(bool ownTimer);
void refreshSaveQueuePanel(QWidget *panel);

LogModule::LogModule(workbench::WorkbenchShell &shell,
                     acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {}

LogModule::~LogModule() {
    if (pollTimer_) {
        pollTimer_->stop();
        pollTimer_->disconnect();
        delete pollTimer_;
    }
}

QString LogModule::moduleId() const { return QStringLiteral("ct.logs"); }

void LogModule::registerWith(workbench::WorkbenchContext &context) {
    log_ = new LogPanel;
    alarms_ = new AlarmPanel(runtime_);
    tasks_ = new TaskQueuePanel(runtime_);
    alarms_->onStatusFeedback = [this](const QString &msg, bool err) {
        detail::reportModuleStatus(shell_, msg, err);
    };
    registered_ &= context.addPanel(QStringLiteral("panel.log"),
        QCoreApplication::translate("CtStudio", "Acquisition Log"),
        log_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.alarms"),
        QCoreApplication::translate("CtStudio", "Device Alarms"),
        alarms_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    registered_ &= context.addPanel(QStringLiteral("panel.tasks"),
        QCoreApplication::translate("CtStudio", "Task Queue"),
        tasks_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});
    saveQueue_ = makeSaveQueuePanel(runtime_ == nullptr);
    registered_ &= context.addPanel(QStringLiteral("panel.saves"),
        QCoreApplication::translate("CtStudio", "Save Queue"),
        saveQueue_, {DockLocation::Bottom, QStringLiteral("activity"), 460, 200});

    const QString pDevice = QCoreApplication::translate("CtStudio", "Settings");
    const QString idDevice = QString::fromLatin1(pages::kSettings);
    const QString grpLogs = QCoreApplication::translate("CtStudio", "Diagnostics & About");

    auto *clear = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Clear Log View"), QStringLiteral("dismiss"));
    QObject::connect(clear, &QAction::triggered, shell_.window(),
        [this]() { if (log_) log_->clearLog(); });
    registered_ &= context.addCommand(QStringLiteral("ct.log.clear"), clear,
        {pDevice, grpLogs, CommandSize::Small, {}, idDevice});

    auto *folder = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Open Log Folder"), QStringLiteral("folder_open"));
    QObject::connect(folder, &QAction::triggered, shell_.window(), []() {
        const auto path = logging::logFilePath();
        if (!path.empty()) {
            QDesktopServices::openUrl(QUrl::fromLocalFile(
                QString::fromStdWString(path.parent_path().wstring())));
        }
    });
    registered_ &= context.addCommand(QStringLiteral("ct.log.folder"), folder,
        {pDevice, grpLogs, CommandSize::Small, {}, idDevice});

    if (runtime_) {
        pollTimer_ = new QTimer(shell_.window());
        pollTimer_->setInterval(500);
        QObject::connect(pollTimer_, &QTimer::timeout, shell_.window(), [this,previous=0]() mutable {
            const auto saves=acq::ImageSaveService::instance().stats();
            const int level=saves.failures?3:saves.pressure?2:saves.used>=saves.capacity*8/10?1:0;
            if(level>previous){
                shell_.showStatusMessage(
                    level == 3 ? QCoreApplication::translate("CtStudio", "Image save failed; please retry in Save Queue")
                    : level == 2 ? QCoreApplication::translate("CtStudio", "Save cache nearly full")
                                 : QCoreApplication::translate("CtStudio", "Save cache reached 80%"),
                    true, 8000);
                if(level==3)shell_.showPanel("panel.saves");
            }
            previous=level;
            const int target = runtime_->acquisition().isRunningOrPaused() ? 250 : 500;
            if (pollTimer_ && pollTimer_->interval() != target) {
                pollTimer_->setInterval(target);
            }
            if (alarms_ && alarms_->isVisible()) alarms_->refreshFromRuntime();
            if (tasks_ && tasks_->isVisible()) tasks_->refreshFromRuntime();
            if (saveQueue_) refreshSaveQueuePanel(saveQueue_);
        });
        pollTimer_->start();
    }
}

SettingsModule::SettingsModule(workbench::WorkbenchShell &shell,
                               acq::AcquisitionRuntime *runtime)
    : shell_(shell), runtime_(runtime) {}

QString SettingsModule::moduleId() const { return QStringLiteral("ct.settings"); }

void SettingsModule::registerWith(workbench::WorkbenchContext &context) {
    const QString pSettings = QCoreApplication::translate("CtStudio", "Settings");
    const QString idSettings = QString::fromLatin1(pages::kSettings);

    auto *settings = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Settings..."), QStringLiteral("settings"),
        QKeySequence(QStringLiteral("Ctrl+,")));
    const auto open = [this](const QString &id, const QString &group = QString()) {
        SettingsDialog dialog(shell_.window(), runtime_, &shell_.commands());
        if (group.isEmpty()) dialog.openForCommand(id);
        else dialog.openForGroup(id, group);
        dialog.onApplied = [this] {
            NotificationManager::instance().syncPreferences();
            const auto minLogLevel = static_cast<logging::Level>(
                AppSettings::instance().minimumLogLevel());
            for (auto *top : QApplication::topLevelWidgets()) {
                if (!top) continue;
                for (auto *panel : top->findChildren<LogPanel *>()) {
                    panel->setMinimumLevel(minLogLevel);
                }
            }
            for (const auto &id : shell_.documentIds()) {
                if (auto *image = dynamic_cast<ImageWindow *>(shell_.documentWidget(id))) {
                    image->applyDisplaySettings();
                }
            }
        };
        dialog.exec();
    };
    QObject::connect(settings, &QAction::triggered, shell_.window(), [open]() {
        open(QStringLiteral("ct.settings.open"));
    });
    registered_ &= context.addCommand(QStringLiteral("ct.settings.open"), settings,
        {pSettings, QCoreApplication::translate("CtStudio", "Appearance & Interaction"), CommandSize::Large, {}, idSettings});

    const auto addSection = [&](const QString &id, const QString &name, const QString &icon) {
        auto *action = detail::makeModuleAction(shell_.window(), name, icon);
        QObject::connect(action, &QAction::triggered, shell_.window(), [open, id] { open(id); });
        const auto group = id == QStringLiteral("ct.settings.interaction")
            ? QCoreApplication::translate("CtStudio", "Appearance & Interaction")
            : id == QStringLiteral("ct.settings.about")
                ? QCoreApplication::translate("CtStudio", "Diagnostics & About") : name;
        registered_ &= context.addCommand(id, action, {pSettings, group, CommandSize::Large, {}, idSettings});
    };
    addSection(QStringLiteral("ct.settings.interaction"), QCoreApplication::translate("CtStudio", "Interaction"), QStringLiteral("cursor"));
    addSection(QStringLiteral("ct.settings.shortcuts"), QCoreApplication::translate("CtStudio", "Shortcuts"), QStringLiteral("keyboard"));
    addSection(QStringLiteral("ct.settings.notifications"), QCoreApplication::translate("CtStudio", "Notifications"), QStringLiteral("pulse"));
    addSection(QStringLiteral("ct.settings.about"), QCoreApplication::translate("CtStudio", "About"), QStringLiteral("document_bullet_list"));

    auto *exportBundle = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "Export Diagnostics..."), QStringLiteral("archive"));
    QObject::connect(exportBundle, &QAction::triggered, shell_.window(), [this]() {
        QString savedPath;
        if (SettingsDialog::exportDiagnosticBundleInteractive(shell_.window(), runtime_, &savedPath)) {
            detail::reportModuleStatus(
                shell_, QCoreApplication::translate("CtStudio", "Exported offline diagnostics bundle: %1").arg(savedPath), false);
        }
    });
    registered_ &= context.addCommand(QStringLiteral("ct.diag.bundle"), exportBundle,
        {pSettings, QCoreApplication::translate("CtStudio", "Diagnostics & About"), CommandSize::Small, {}, idSettings});

    auto *userManual = detail::makeModuleAction(
        shell_.window(), QCoreApplication::translate("CtStudio", "User Manual"),
        QStringLiteral("document_bullet_list"), QKeySequence(QStringLiteral("F1")));
    userManual->setToolTip(QCoreApplication::translate(
        "CtStudio", "Open the complete feature, operation and safety guide."));
    QObject::connect(userManual, &QAction::triggered, shell_.window(), [this]() {
        UserManualDialog::showManual(shell_.window());
    });
    registered_ &= context.addCommand(QStringLiteral("ct.help.manual"), userManual,
        {pSettings, QCoreApplication::translate("CtStudio", "Diagnostics & About"), CommandSize::Large, {}, idSettings});

    auto *spacing = detail::makeModuleAction(shell_.window(),
        QCoreApplication::translate("CtStudio", "Pixel spacing"), QStringLiteral("ruler"));
    QObject::connect(spacing, &QAction::triggered, shell_.window(), [open] { open(QStringLiteral("ct.measure.spacing")); });
    registered_ &= context.addCommand(QStringLiteral("ct.measure.spacing"), spacing,
        {QCoreApplication::translate("CtStudio", "Measure"), QCoreApplication::translate("CtStudio", "Scale"),
         CommandSize::Large, {}, QString::fromLatin1(pages::kMeasure)});
    shell_.movePage(QString::fromLatin1(pages::kDevice), 1);
    shell_.orderGroups(QString::fromLatin1(pages::kDevice),
                       {i18n::tr("Devices"), i18n::tr("AEOS"), i18n::tr("Scan Control"),
                        i18n::tr("Safety & Status")});
    shell_.orderGroups(QString::fromLatin1(pages::kImage),
                       {i18n::tr("Image Window"), i18n::tr("Zoom & Rotate"),
                        i18n::tr("Display Adjustments"), i18n::tr("Crosshair")});
    shell_.orderGroups(QString::fromLatin1(pages::kEnhance),
                       {i18n::tr("Calibration & Averaging"), i18n::tr("Denoise"),
                        i18n::tr("Sharpen"), i18n::tr("Contrast"), i18n::tr("Presets")});
    shell_.orderGroups(QString::fromLatin1(pages::kRestore),
                       {i18n::tr("Restoration"), i18n::tr("Frequency"), i18n::tr("Morphology"),
                        i18n::tr("Registration & Fusion"), i18n::tr("History")});
    shell_.orderGroups(QString::fromLatin1(pages::kMeasure),
                       {i18n::tr("Geometric Measurement"), i18n::tr("Edge Detection"),
                        i18n::tr("Scale"), i18n::tr("Results"), i18n::tr("Undo & Redo")});
    shell_.orderGroups(QString::fromLatin1(pages::kWorkspace),
                       {i18n::tr("Split"), i18n::tr("Arrange Windows"), i18n::tr("Dock Panels"),
                        i18n::tr("Layouts")});
    shell_.orderGroups(idSettings,
                       {i18n::tr("Appearance & Interaction"), i18n::tr("Shortcuts"),
                        i18n::tr("Notifications"), i18n::tr("Diagnostics & About")});
    QSet<QString> groups;
    for (const auto &cmd : shell_.commands().commands()) {
        if (!cmd.id.startsWith(QStringLiteral("ct."))) continue;
        const QString key = cmd.page + QChar(0x1f) + cmd.group;
        if (groups.contains(key)) continue;
        groups.insert(key);
        auto *option = new QAction(QIcon(QStringLiteral(":/ct/options.svg")),
            QCoreApplication::translate("CtStudio", "%1 settings").arg(cmd.group), shell_.window());
        option->setObjectName(QStringLiteral("options.") + cmd.id);
        QObject::connect(option, &QAction::triggered, shell_.window(),
            [open, page = cmd.page, group = cmd.group] { open(page, group); });
        registered_ &= shell_.setGroupOption(cmd.page, cmd.group, option);
    }

    registered_ &= context.addSettingsPage(QStringLiteral("ct.settings.info"),
        QStringLiteral("CTStudio"), [](QWidget *parent) -> QWidget * {
            return new QLabel(QCoreApplication::translate("CtStudio", "CTStudio Image and Device Workspace Settings"), parent);
        });
}

void applySavedShortcuts(workbench::CommandRegistry &registry) {
    const QString raw = AppSettings::instance().customShortcutsJson();
    if (raw.isEmpty()) return;
    const QJsonDocument doc = QJsonDocument::fromJson(raw.toUtf8());
    if (!doc.isObject()) return;
    const QJsonObject obj = doc.object();

    const auto commands = registry.commands();
    QHash<QString, QKeySequence> desired;
    QSet<QString> customizedIds;
    for (const auto &cmd : commands) {
        if (!cmd.action) continue;
        desired.insert(cmd.id, cmd.shortcutLocked ? cmd.defaultShortcut : cmd.action->shortcut());
    }

    for (auto it = obj.constBegin(); it != obj.constEnd(); ++it) {
        if (!it.value().isString()) continue;
        const QString id = it.key();
        if (!desired.contains(id) || registry.isShortcutLocked(id)) continue;
        const QKeySequence seq = QKeySequence::fromString(it.value().toString(), QKeySequence::PortableText);
        if (!seq.isEmpty() && registry.isShortcutReserved(seq, id)) continue;
        desired.insert(id, seq);
        customizedIds.insert(id);
    }

    QHash<QString, QKeySequence> accepted;
    for (const auto &cmd : commands) {
        if (cmd.action && cmd.shortcutLocked) {
            accepted.insert(cmd.id, cmd.defaultShortcut);
        }
    }
    auto conflictsWithAccepted = [&](const QKeySequence &seq, const QString &selfId) {
        if (seq.isEmpty()) return false;
        for (auto it = accepted.constBegin(); it != accepted.constEnd(); ++it) {
            if (it.key() == selfId) continue;
            if (workbench::CommandRegistry::shortcutsConflict(it.value(), seq)) return true;
        }
        return false;
    };
    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked) continue;
        const QKeySequence seq = desired.value(cmd.id);
        if (!customizedIds.contains(cmd.id)) {
            if (!conflictsWithAccepted(seq, cmd.id)) {
                accepted.insert(cmd.id, seq);
            } else {
                accepted.insert(cmd.id, QKeySequence());
            }
        }
    }
    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked || !customizedIds.contains(cmd.id)) continue;
        const QKeySequence seq = desired.value(cmd.id);
        if (!conflictsWithAccepted(seq, cmd.id)) {
            accepted.insert(cmd.id, seq);
        } else if (!conflictsWithAccepted(cmd.defaultShortcut, cmd.id)) {
            accepted.insert(cmd.id, cmd.defaultShortcut);
        } else {
            accepted.insert(cmd.id, QKeySequence());
        }
    }

    for (const auto &cmd : commands) {
        if (!cmd.action || cmd.shortcutLocked) continue;
        registry.setShortcut(cmd.id, accepted.value(cmd.id, cmd.defaultShortcut));
    }
}

} // namespace ct
