#include "ui/dialogs/SettingsDialogInternal.h"
#include "i18n/TranslatorLoader.h"
#include "DetectorImagePage.h"
#include "modules/ModuleHelpers.h"

#include "AppSettings.h"
#include "acquisition/AcquisitionRuntime.h"
#include "plugins/PluginManager.h"
#include "ui/dialogs/LoginDialog.h"

#include <workbench/CommandRegistry.h>

#include <QAction>
#include <QCheckBox>
#include <QComboBox>
#include <QCoreApplication>
#include <QDialogButtonBox>
#include <QDir>
#include <QFileDialog>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QInputDialog>
#include <QKeySequenceEdit>
#include <QLabel>
#include <QLineEdit>
#include <QListWidget>
#include <QMessageBox>
#include <QPushButton>
#include <QSignalBlocker>
#include <QSpinBox>
#include <QTableWidget>
#include <QVBoxLayout>

namespace ct {

using settings_detail::CardBuilder;
using settings_detail::noteLabel;

void SettingsDialog::buildShortcutsPage() {
    shortcutsPageIndex_ = nav_->count();
    auto *shortcutsPage = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Shortcuts"),
        QCoreApplication::translate(
            "CtStudio",
            "Customize keyboard shortcuts (Ctrl+S Save Layout is reserved); changes take effect immediately on save."),
        QStringLiteral("keyboard"));
    auto *scFilterRow = new QHBoxLayout;
    shortcutSearchEdit_ = new QLineEdit(this);
    shortcutSearchEdit_->setPlaceholderText(ct::i18n::tr("Filter by command name or group..."));
    auto *resetScBtn = new QPushButton(ct::i18n::tr("Restore Default Shortcuts"), this);
    resetScBtn->setProperty("variant", QStringLiteral("secondary"));
    scFilterRow->addWidget(shortcutSearchEdit_, 1);
    scFilterRow->addWidget(resetScBtn);
    shortcutsPage->addLayout(scFilterRow);

    shortcutConflictLabel_ = new QLabel(this);
    shortcutConflictLabel_->setProperty("semanticRole", QStringLiteral("warning"));
    shortcutConflictLabel_->setVisible(false);
    shortcutsPage->addWidget(shortcutConflictLabel_);

    shortcutTable_ = new QTableWidget(0, 4, this);
    shortcutTable_->setHorizontalHeaderLabels(
        {ct::i18n::tr("Category"), ct::i18n::tr("Command Name"), ct::i18n::tr("Shortcuts"),
         ct::i18n::tr("Action")});
    shortcutTable_->verticalHeader()->setVisible(false);
    shortcutTable_->setMinimumHeight(340);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::Interactive);
    shortcutTable_->setColumnWidth(0, 145);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::Stretch);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(2, 175);
    shortcutTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::Fixed);
    shortcutTable_->setColumnWidth(3, 76);
    shortcutsPage->addWidget(shortcutTable_, 1);

    connect(shortcutSearchEdit_, &QLineEdit::textChanged, this,
            [this](const QString &txt) { populateShortcutsTable(txt); });
    connect(resetScBtn, &QPushButton::clicked, this, [this]() {
        if (!commands_) return;
        for (const auto &cmd : commands_->commands()) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        populateShortcutsTable(shortcutSearchEdit_->text());
    });
}

void SettingsDialog::buildRbacPage() {
    rbacPageIndex_ = nav_->count();
    auto *rbacPage = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Users & Permissions"),
        QCoreApplication::translate(
            "CtStudio",
            "Manage accounts, 3-role RBAC policies (Operator / Engineer / Admin), and audit log exports."),
        QStringLiteral("shield"));

    CardBuilder sessionCard(rbacPage, ct::i18n::tr("Current Session"), this);
    auto *sessionWrap = new QWidget(this);
    auto *sessionWrapLay = new QVBoxLayout(sessionWrap);
    sessionWrapLay->setContentsMargins(0, 0, 0, 0);
    sessionWrapLay->setSpacing(6);
    rbacSessionLabel_ = noteLabel(ct::i18n::tr("Current account: operator · Operator"), sessionWrap);
    auto *sessionBtns = new QWidget(sessionWrap);
    auto *sessionBtnLayout = new QHBoxLayout(sessionBtns);
    sessionBtnLayout->setContentsMargins(0, 0, 0, 0);
    sessionBtnLayout->setSpacing(6);
    rbacSwitchBtn_ = new QPushButton(ct::i18n::tr("Switch Account / Sign In"), sessionBtns);
    rbacSwitchBtn_->setObjectName(QStringLiteral("RbacSwitchAccountBtn"));
    rbacSwitchBtn_->setProperty("variant", QStringLiteral("primary"));
    rbacChangePwBtn_ = new QPushButton(ct::i18n::tr("Change Current Password"), sessionBtns);
    rbacChangePwBtn_->setObjectName(QStringLiteral("RbacChangePwBtn"));
    rbacChangePwBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacLockBtn_ = new QPushButton(ct::i18n::tr("Lock Session Now"), sessionBtns);
    rbacLockBtn_->setObjectName(QStringLiteral("RbacLockSessionBtn"));
    rbacLockBtn_->setProperty("variant", QStringLiteral("secondary"));
    sessionBtnLayout->addWidget(rbacSwitchBtn_);
    sessionBtnLayout->addWidget(rbacChangePwBtn_);
    sessionBtnLayout->addWidget(rbacLockBtn_);
    sessionBtnLayout->addStretch();
    sessionWrapLay->addWidget(rbacSessionLabel_);
    sessionWrapLay->addWidget(sessionBtns);
    sessionCard.addFullWidthRow(QString(), QString(), sessionWrap);

    connect(rbacSwitchBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        ui::LoginDialog dlg(&runtime_->auth(), false, this);
        if (dlg.exec() == QDialog::Accepted) {
            refreshRbacPage();
        }
    });
    connect(rbacChangePwBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        ui::LoginDialog dlg(&runtime_->auth(), true, this);
        if (dlg.exec() == QDialog::Accepted) {
            refreshRbacPage();
        }
    });
    connect(rbacLockBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        runtime_->auth().lockSession();
        refreshRbacPage();
    });

    CardBuilder policyCard(rbacPage, ct::i18n::tr("Security Policy (Admin only)"), this);
    auto *policyRow = new QWidget(this);
    auto *policyLayout = new QHBoxLayout(policyRow);
    policyLayout->setContentsMargins(0, 0, 0, 0);
    policyLayout->setSpacing(12);

    rbacMaxFailSpin_ = new QSpinBox(policyRow);
    rbacMaxFailSpin_->setRange(1, 20);
    rbacMaxFailSpin_->setFixedWidth(96);
    rbacMaxFailSpin_->setToolTip(ct::i18n::tr("Temporarily lock account after this many consecutive failed sign-in attempts"));

    rbacLockoutSecSpin_ = new QSpinBox(policyRow);
    rbacLockoutSecSpin_->setRange(10, 3600);
    rbacLockoutSecSpin_->setSuffix(ct::i18n::tr(" s"));
    rbacLockoutSecSpin_->setFixedWidth(104);
    rbacLockoutSecSpin_->setToolTip(ct::i18n::tr("Cooldown duration before automatic unlock after brute-force lockout"));

    rbacIdleTimeoutSpin_ = new QSpinBox(policyRow);
    rbacIdleTimeoutSpin_->setRange(0, 86400);
    rbacIdleTimeoutSpin_->setSuffix(ct::i18n::tr(" s"));
    rbacIdleTimeoutSpin_->setFixedWidth(104);
    rbacIdleTimeoutSpin_->setToolTip(ct::i18n::tr("Automatically lock and drop privilege after inactivity (0 disables)"));

    auto addPolicyField = [policyRow, policyLayout](const QString &labelText, QSpinBox *spin) {
        auto *lbl = new QLabel(labelText, policyRow);
        policyLayout->addWidget(lbl);
        policyLayout->addWidget(spin);
    };
    addPolicyField(ct::i18n::tr("Max Failures"), rbacMaxFailSpin_);
    addPolicyField(ct::i18n::tr("Lockout Duration"), rbacLockoutSecSpin_);
    addPolicyField(ct::i18n::tr("Idle Timeout"), rbacIdleTimeoutSpin_);
    policyLayout->addStretch(1);
    policyCard.addFullWidthRow(QString(), QString(), policyRow);

    rbacStartupRoleCombo_ = new QComboBox(this);
    rbacStartupRoleCombo_->setObjectName(QStringLiteral("RbacStartupRoleCombo"));
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Operator"), 0);
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Engineer"), 1);
    rbacStartupRoleCombo_->addItem(QCoreApplication::translate("CtStudio", "Admin"), 2);
    rbacStartupRoleCombo_->setToolTip(QCoreApplication::translate(
        "CtStudio",
        "Default login role automatically applied on next CTStudio startup (only Engineer/Admin can modify; manual lock and idle timeout remain active)"));
    policyCard.addRow(
        QCoreApplication::translate("CtStudio", "Startup Default Login Role"),
        QCoreApplication::translate(
            "CtStudio", "Select the initial role entered automatically when opening CTStudio"),
        rbacStartupRoleCombo_);

    CardBuilder usersCard(rbacPage, ct::i18n::tr("User Directory & Audit Management"), this);
    rbacNoticeLabel_ =
        noteLabel(ct::i18n::tr("Only Admin accounts can create, modify, or delete users and export audit logs."), this);
    usersCard.addFullWidthRow(QString(), QString(), rbacNoticeLabel_);

    rbacUsersTable_ = new QTableWidget(0, 5, this);
    rbacUsersTable_->setObjectName(QStringLiteral("RbacUsersTable"));
    rbacUsersTable_->setHorizontalHeaderLabels(
        {ct::i18n::tr("Username"), ct::i18n::tr("Display Name"), ct::i18n::tr("Role"),
         ct::i18n::tr("Status"), ct::i18n::tr("Password Policy")});
    rbacUsersTable_->horizontalHeader()->setSectionResizeMode(QHeaderView::Stretch);
    rbacUsersTable_->verticalHeader()->setVisible(false);
    rbacUsersTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    rbacUsersTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    rbacUsersTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    rbacUsersTable_->setMinimumHeight(98);
    rbacUsersTable_->setMaximumHeight(112);
    usersCard.addFullWidthRow(QString(), QString(), rbacUsersTable_);

    auto *userBtns = new QWidget(this);
    auto *userBtnLayout = new QHBoxLayout(userBtns);
    userBtnLayout->setContentsMargins(0, 0, 0, 0);
    userBtnLayout->setSpacing(6);
    rbacCreateUserBtn_ = new QPushButton(ct::i18n::tr("New User"), userBtns);
    rbacCreateUserBtn_->setObjectName(QStringLiteral("RbacCreateUserBtn"));
    rbacCreateUserBtn_->setProperty("variant", QStringLiteral("primary"));
    rbacRoleBtn_ = new QPushButton(ct::i18n::tr("Change Role"), userBtns);
    rbacRoleBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacResetPwBtn_ = new QPushButton(ct::i18n::tr("Reset Password"), userBtns);
    rbacResetPwBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacToggleEnableBtn_ = new QPushButton(ct::i18n::tr("Enable / Disable"), userBtns);
    rbacToggleEnableBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacDeleteUserBtn_ = new QPushButton(ct::i18n::tr("Delete User"), userBtns);
    rbacDeleteUserBtn_->setProperty("variant", QStringLiteral("secondary"));
    rbacExportAuditBtn_ = new QPushButton(ct::i18n::tr("Export Audit..."), userBtns);
    rbacExportAuditBtn_->setProperty("variant", QStringLiteral("secondary"));
    for (auto *b : {rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_, rbacToggleEnableBtn_,
                    rbacDeleteUserBtn_, rbacExportAuditBtn_}) {
        userBtnLayout->addWidget(b);
    }
    userBtnLayout->addStretch();
    usersCard.addFullWidthRow(QString(), QString(), userBtns);

    auto selectedUserId = [this]() -> QString {
        if (!rbacUsersTable_ || rbacUsersTable_->currentRow() < 0) return {};
        auto *item = rbacUsersTable_->item(rbacUsersTable_->currentRow(), 0);
        return item ? item->text() : QString();
    };
    connect(rbacCreateUserBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_) return;
        QDialog dlg(this);
        dlg.setWindowTitle(ct::i18n::tr("Create System Account"));
        dlg.setMinimumWidth(340);
        auto *form = new QFormLayout(&dlg);
        auto *idEdit = new QLineEdit(&dlg);
        auto *nameEdit = new QLineEdit(&dlg);
        auto *roleBox = new QComboBox(&dlg);
        roleBox->addItem(ct::i18n::tr("Operator (Standard)"),
                         static_cast<int>(acq::UserRole::Operator));
        roleBox->addItem(ct::i18n::tr("Engineer (Maintenance)"),
                         static_cast<int>(acq::UserRole::MaintenanceEngineer));
        roleBox->addItem(ct::i18n::tr("Admin (Administrator)"), static_cast<int>(acq::UserRole::Admin));
        auto *pwEdit = new QLineEdit(&dlg);
        pwEdit->setEchoMode(QLineEdit::Password);
        auto *box = new QDialogButtonBox(QDialogButtonBox::Ok | QDialogButtonBox::Cancel, &dlg);
        form->addRow(ct::i18n::tr("Username"), idEdit);
        form->addRow(ct::i18n::tr("Display Name"), nameEdit);
        form->addRow(ct::i18n::tr("Role"), roleBox);
        form->addRow(ct::i18n::tr("Initial Password (≥6 chars)"), pwEdit);
        form->addRow(box);
        connect(box, &QDialogButtonBox::accepted, &dlg, &QDialog::accept);
        connect(box, &QDialogButtonBox::rejected, &dlg, &QDialog::reject);
        if (dlg.exec() != QDialog::Accepted) return;
        std::string err;
        const auto role = static_cast<acq::UserRole>(roleBox->currentData().toInt());
        if (!runtime_->auth().createUser(idEdit->text().trimmed().toStdString(),
                                         nameEdit->text().trimmed().toStdString(),
                                         pwEdit->text().toStdString(), role, true, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Failed to Create User"), QString::fromStdString(err));
            return;
        }
        runtime_->alarms().recordAudit(runtime_->auth().currentRole(), "RBAC", "SYSTEM", {},
                                       runtime_->devices().nextCommandId(), "createUser",
                                       idEdit->text().trimmed().toStdString(), true);
        refreshRbacPage();
    });
    connect(rbacRoleBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        const QStringList choices{ct::i18n::tr("Operator"), ct::i18n::tr("Engineer"),
                                  ct::i18n::tr("Admin")};
        bool ok = false;
        const QString chosen = QInputDialog::getItem(
            this, ct::i18n::tr("Change Account Role"), ct::i18n::tr("Select a new role for %1:").arg(uid),
            choices, 0, false, &ok);
        if (!ok) return;
        acq::UserRole r = acq::UserRole::Operator;
        if (chosen == ct::i18n::tr("Engineer")) r = acq::UserRole::MaintenanceEngineer;
        else if (chosen == ct::i18n::tr("Admin")) r = acq::UserRole::Admin;
        std::string err;
        if (!runtime_->auth().setUserRole(uid.toStdString(), r, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Failed to Change Role"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacResetPwBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        bool ok = false;
        const QString pw = QInputDialog::getText(
            this, ct::i18n::tr("Reset User Password"),
            ct::i18n::tr("Enter new temporary password for %1 (≥6 chars):").arg(uid), QLineEdit::Password,
            QString(), &ok);
        if (!ok || pw.isEmpty()) return;
        std::string err;
        if (!runtime_->auth().resetUserPassword(uid.toStdString(), pw.toStdString(), true, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Failed to Reset Password"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacToggleEnableBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        const int row = rbacUsersTable_->currentRow();
        const bool curEnabled = rbacUsersTable_->item(row, 3)->text() == ct::i18n::tr("Enable");
        std::string err;
        if (!runtime_->auth().setUserEnabled(uid.toStdString(), !curEnabled, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Operation Failed"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacDeleteUserBtn_, &QPushButton::clicked, this, [this, selectedUserId]() {
        if (!runtime_) return;
        const QString uid = selectedUserId();
        if (uid.isEmpty()) return;
        std::string err;
        if (!runtime_->auth().deleteUser(uid.toStdString(), &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Delete Failed"), QString::fromStdString(err));
            return;
        }
        refreshRbacPage();
    });
    connect(rbacExportAuditBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_ || !runtime_->auth().hasPermission(security::Permission::ExportAuditLogs)) {
            QMessageBox::warning(this, ct::i18n::tr("Insufficient Permission"),
                                 ct::i18n::tr("Only Admin accounts can export redacted audit logs."));
            return;
        }
        const QString outFile = QFileDialog::getSaveFileName(
            this, ct::i18n::tr("Export Redacted Audit Log"),
            QDir::home().filePath(QStringLiteral("ctstudio-audit-export.json")),
            QStringLiteral("JSON (*.json)"));
        if (outFile.isEmpty()) return;
        std::string err;
        if (!runtime_->alarms().writeRedactedDiagnosticsFile(
                std::filesystem::path(outFile.toStdWString()), "{\"exportKind\":\"RBAC_AUDIT\"}",
                &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Export failed"), QString::fromStdString(err));
            return;
        }
        QMessageBox::information(this, ct::i18n::tr("Audit Log Exported"), outFile);
    });
    rbacPage->addStretch();
}

void SettingsDialog::buildPluginsPage() {
    pluginsPageIndex_ = nav_->count();
    auto *pluginsPage = addSettingsPage(
        QCoreApplication::translate("CtStudio", "Plugin Manager"),
        QCoreApplication::translate(
            "CtStudio",
            "Inspect discovered pure C ABI algorithm and detector plugins; only Admin can enable/disable plugins (restart required)."),
        QStringLiteral("plug_connected"));

    CardBuilder pluginCard(
        pluginsPage, QCoreApplication::translate("CtStudio", "Discovered Plugins & Status"), this);
    pluginRestartBanner_ = noteLabel(
        QCoreApplication::translate(
            "CtStudio", "Plugin enable state changed. Restart CTStudio to apply changes."),
        this);
    pluginRestartBanner_->setObjectName(QStringLiteral("PluginRestartBanner"));
    pluginRestartBanner_->setVisible(false);
    pluginCard.addFullWidthRow(QString(), QString(), pluginRestartBanner_);

    pluginRoleNotice_ = noteLabel(
        QCoreApplication::translate(
            "CtStudio",
            "Only Admin accounts can enable/disable plugins; current account is read-only."),
        this);
    pluginRoleNotice_->setObjectName(QStringLiteral("PluginRoleNotice"));
    pluginCard.addFullWidthRow(QString(), QString(), pluginRoleNotice_);

    pluginsTable_ = new QTableWidget(0, 5, this);
    pluginsTable_->setObjectName(QStringLiteral("PluginsTable"));
    pluginsTable_->setHorizontalHeaderLabels(
        {QCoreApplication::translate("CtStudio", "Plugin Name"),
         QCoreApplication::translate("CtStudio", "Kind"),
         QCoreApplication::translate("CtStudio", "Version / ABI"),
         QCoreApplication::translate("CtStudio", "Status"),
         QCoreApplication::translate("CtStudio", "Details")});
    pluginsTable_->horizontalHeader()->setSectionResizeMode(0, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(1, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(2, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(3, QHeaderView::ResizeToContents);
    pluginsTable_->horizontalHeader()->setSectionResizeMode(4, QHeaderView::Stretch);
    pluginsTable_->verticalHeader()->setVisible(false);
    pluginsTable_->setSelectionBehavior(QAbstractItemView::SelectRows);
    pluginsTable_->setSelectionMode(QAbstractItemView::SingleSelection);
    pluginsTable_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    pluginsTable_->setMinimumHeight(140);
    pluginsTable_->setMaximumHeight(220);
    pluginCard.addFullWidthRow(QString(), QString(), pluginsTable_);

    auto *pluginBtnRow = new QWidget(this);
    auto *pluginBtnLayout = new QHBoxLayout(pluginBtnRow);
    pluginBtnLayout->setContentsMargins(0, 0, 0, 0);
    pluginBtnLayout->setSpacing(6);
    pluginEnableBtn_ =
        new QPushButton(QCoreApplication::translate("CtStudio", "Enable Plugin"), pluginBtnRow);
    pluginEnableBtn_->setObjectName(QStringLiteral("PluginEnableBtn"));
    pluginEnableBtn_->setProperty("variant", QStringLiteral("primary"));
    pluginDisableBtn_ =
        new QPushButton(QCoreApplication::translate("CtStudio", "Disable Plugin"), pluginBtnRow);
    pluginDisableBtn_->setObjectName(QStringLiteral("PluginDisableBtn"));
    pluginDisableBtn_->setProperty("variant", QStringLiteral("secondary"));
    pluginRescanBtn_ =
        new QPushButton(QCoreApplication::translate("CtStudio", "Rescan"), pluginBtnRow);
    pluginRescanBtn_->setObjectName(QStringLiteral("PluginRescanBtn"));
    pluginRescanBtn_->setProperty("variant", QStringLiteral("secondary"));
    pluginBtnLayout->addWidget(pluginEnableBtn_);
    pluginBtnLayout->addWidget(pluginDisableBtn_);
    pluginBtnLayout->addWidget(pluginRescanBtn_);
    pluginBtnLayout->addStretch(1);
    pluginCard.addFullWidthRow(QString(), QString(), pluginBtnRow);
    pluginsPage->addStretch();

    auto selectedPluginId = [this]() -> QString {
        if (!pluginsTable_) return {};
        const int row = pluginsTable_->currentRow();
        if (row < 0) return {};
        auto *item = pluginsTable_->item(row, 0);
        return item ? item->data(Qt::UserRole).toString() : QString();
    };
    auto updatePluginButtons = [this, selectedPluginId]() {
        if (!pluginEnableBtn_ || !pluginDisableBtn_ || !pluginRescanBtn_) return;
        const bool isAdmin =
            runtime_ && runtime_->auth().hasPermission(security::Permission::ManagePlugins);
        const bool hasSel = !selectedPluginId().isEmpty();
        pluginEnableBtn_->setEnabled(isAdmin && hasSel);
        pluginDisableBtn_->setEnabled(isAdmin && hasSel);
        pluginRescanBtn_->setEnabled(isAdmin);
    };
    connect(pluginsTable_, &QTableWidget::currentCellChanged, this,
            [updatePluginButtons](int, int, int, int) { updatePluginButtons(); });
    connect(pluginEnableBtn_, &QPushButton::clicked, this, [this, selectedPluginId]() {
        const QString id = selectedPluginId();
        if (id.isEmpty()) return;
        QString err;
        if (!plugins::PluginManager::instance().setPluginEnabled(
                id, true, runtime_ ? &runtime_->auth() : nullptr,
                runtime_ ? &runtime_->alarms() : nullptr, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Failed to Enable Plugin"), err);
            return;
        }
        refreshPluginsPage();
    });
    connect(pluginDisableBtn_, &QPushButton::clicked, this, [this, selectedPluginId]() {
        const QString id = selectedPluginId();
        if (id.isEmpty()) return;
        QString err;
        if (!plugins::PluginManager::instance().setPluginEnabled(
                id, false, runtime_ ? &runtime_->auth() : nullptr,
                runtime_ ? &runtime_->alarms() : nullptr, &err)) {
            QMessageBox::warning(this, ct::i18n::tr("Failed to Disable Plugin"), err);
            return;
        }
        refreshPluginsPage();
    });
    connect(pluginRescanBtn_, &QPushButton::clicked, this, [this]() {
        if (!runtime_ || !runtime_->auth().hasPermission(security::Permission::ManagePlugins)) {
            QMessageBox::warning(this, ct::i18n::tr("Insufficient Permission"),
                                 ct::i18n::tr("Only Admin accounts can rescan plugins."));
            return;
        }
        auto &mgr = plugins::PluginManager::instance();
        mgr.scanAndLoad(mgr.lastConfig(), &runtime_->devices(), &runtime_->alarms());
        refreshPluginsPage();
    });
}

void SettingsDialog::buildAcquisitionPages() {
    const auto addSpin = [this](CardBuilder &card, const QString &label, int min, int max) {
        auto *spin = new QSpinBox(this);
        spin->setRange(min, max);
        card.addRow(label, {}, spin);
        return spin;
    };

    auto *device = addSettingsPage(i18n::tr("Device management settings"),
                                   i18n::tr("Device information and panel refresh preferences."),
                                   QStringLiteral("plug_connected"));
    CardBuilder deviceCard(device, i18n::tr("Device panels"), this);
    deviceCard.addRow(i18n::tr("Active device pair"), {},
                      new QLabel(runtime_ ? detail::friendlyPairShort(runtime_->devices().activePair())
                                          : i18n::tr("Unavailable"),
                                 this));
    deviceRefresh_ = new QCheckBox(i18n::tr("Refresh automatically while idle"), this);
    deviceRefresh_->setObjectName(QStringLiteral("DeviceAutoRefresh"));
    deviceCard.addRow(i18n::tr("Detector and motion panels"), {}, deviceRefresh_);
    device->addStretch();

    auto *scan = addSettingsPage(
        i18n::tr("Scan control settings"),
        i18n::tr("Defaults for the next Scan Recipe panel. Existing recipes and active scans keep their values."),
        QStringLiteral("scan_dash"));
    CardBuilder scanCard(scan, i18n::tr("Scan recipe defaults"), this);
    scanFlow_ = new QComboBox(this);
    scanFlow_->addItems({i18n::tr("Area Live Preview (Preview)"),
                         i18n::tr("Area DR Exposure (Area DR)"),
                         i18n::tr("SZ/DZ Line DR (Line DR)"),
                         i18n::tr("Area Step CT (Step CT)"),
                         i18n::tr("Area Continuous CT (Cont. CT)"),
                         i18n::tr("Line Tomography CT (Line CT)")});
    scanCard.addRow(i18n::tr("Scan Flow"), {}, scanFlow_);
    scanSamples_ = addSpin(scanCard, i18n::tr("Frames / Projections"), 1, 3600);
    scanSamples_->setObjectName(QStringLiteral("ScanDefaultSamples"));
    scanAverage_ = addSpin(scanCard, i18n::tr("Frame Averaging"), 1, 64);
    scanDiscard_ = addSpin(scanCard, i18n::tr("Discard Frames"), 0, 16);
    scan->addStretch();

    auto *aeos = addSettingsPage(
        i18n::tr("AEOS settings"),
        i18n::tr("Defaults for the next AEOS window. Profiles are validated when a session starts."),
        QStringLiteral("scan_dash"));
    CardBuilder aeosCard(aeos, i18n::tr("Exposure optimization defaults"), this);
    aeosMode_ = new QComboBox(this);
    aeosMode_->addItems({i18n::tr("Semi-automatic"), i18n::tr("Automatic")});
    aeosCard.addRow(i18n::tr("Default mode"), {}, aeosMode_);
    aeosSearch_ = new QComboBox(this);
    aeosSearch_->addItems({i18n::tr("Quick search"), i18n::tr("Complete search")});
    aeosCard.addRow(i18n::tr("Search strategy"), {}, aeosSearch_);
    aeosBudget_ = addSpin(aeosCard, i18n::tr("Search budget (seconds)"), 1, 86400);
    aeosBudget_->setObjectName(QStringLiteral("AeosDefaultBudget"));
    aeosProfile_ = new QComboBox(this);
    aeosProfile_->addItem(i18n::tr("Use the first available profile"), QString());
    aeosProfile_->setEnabled(runtime_ != nullptr);
    if (runtime_) {
        const auto pair = runtime_->devices().activePair();
        aeosPairKey_ = QString::number(static_cast<int>(pair));
        for (const auto &profile : runtime_->catalog().autoExposureProfiles(pair))
            aeosProfile_->addItem(profile.id, profile.id);
    }
    aeosCard.addRow(i18n::tr("Default profile for this device pair"), {}, aeosProfile_);
    aeos->addStretch();

    auto *imagePage = addSettingsPage(
        i18n::tr("Detector image"),
        i18n::tr("Rotate, flip, then select a region in the corrected image."),
        QStringLiteral("image"));
    detectorImagePageIndex_ = nav_->count() - 1;
    imagePage_ = new DetectorImagePage(runtime_);
    imagePage->addWidget(imagePage_, 1);
}

void SettingsDialog::refreshRbacPage() {
    if (!rbacSessionLabel_) return;
    if (!runtime_) {
        rbacSessionLabel_->setText(ct::i18n::tr("Runtime not attached (standalone settings mode)"));
        for (auto *w : QList<QWidget *>{rbacSwitchBtn_, rbacChangePwBtn_, rbacLockBtn_,
                                       rbacMaxFailSpin_, rbacLockoutSecSpin_, rbacIdleTimeoutSpin_,
                                       rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_,
                                       rbacToggleEnableBtn_, rbacDeleteUserBtn_,
                                       rbacExportAuditBtn_}) {
            if (w) w->setEnabled(false);
        }
        return;
    }
    auto &auth = runtime_->auth();
    const bool locked = auth.isLocked();
    const auto role = auth.currentRole();
    const bool isAdmin = auth.hasPermission(security::Permission::ManageUsers);
    const auto roleLabel = [](acq::UserRole r) {
        switch (r) {
        case acq::UserRole::Operator: return ct::i18n::tr("Operator");
        case acq::UserRole::MaintenanceEngineer: return ct::i18n::tr("Engineer");
        case acq::UserRole::Admin: return ct::i18n::tr("Admin");
        }
        return ct::i18n::tr("Operator");
    };
    rbacSessionLabel_->setText(
        ct::i18n::tr("Account: %1 · Role: %2 · Status: %3")
            .arg(QString::fromStdString(auth.currentUserId()), roleLabel(role),
                 locked ? ct::i18n::tr("Locked (restricted to Operator)")
                        : (auth.mustChangePassword() ? ct::i18n::tr("Active (password change recommended)")
                                                     : ct::i18n::tr("Authenticated"))));
    rbacSwitchBtn_->setEnabled(true);
    rbacChangePwBtn_->setEnabled(!locked);
    rbacLockBtn_->setEnabled(!locked);

    const auto pol = auth.securityPolicy();
    rbacMaxFailSpin_->setValue(pol.maxFailedAttempts);
    rbacLockoutSecSpin_->setValue(pol.lockoutSeconds);
    rbacIdleTimeoutSpin_->setValue(pol.idleTimeoutSeconds);
    rbacMaxFailSpin_->setEnabled(isAdmin);
    rbacLockoutSecSpin_->setEnabled(isAdmin);
    rbacIdleTimeoutSpin_->setEnabled(isAdmin);
    if (rbacStartupRoleCombo_) {
        const QSignalBlocker blockRole(rbacStartupRoleCombo_);
        const int idx = rbacStartupRoleCombo_->findData(AppSettings::instance().defaultStartupRole());
        rbacStartupRoleCombo_->setCurrentIndex(idx >= 0 ? idx : 0);
        // A5 hardening: Only unlocked Admin may modify the default startup role setting.
        rbacStartupRoleCombo_->setEnabled(isAdmin);
    }

    rbacNoticeLabel_->setVisible(!isAdmin);
    for (auto *btn : {rbacCreateUserBtn_, rbacRoleBtn_, rbacResetPwBtn_, rbacToggleEnableBtn_,
                      rbacDeleteUserBtn_, rbacExportAuditBtn_}) {
        btn->setEnabled(isAdmin);
    }

    const auto list = auth.users();
    rbacUsersTable_->setRowCount(static_cast<int>(list.size()));
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &u = list[static_cast<std::size_t>(i)];
        rbacUsersTable_->setItem(i, 0, new QTableWidgetItem(QString::fromStdString(u.userId)));
        rbacUsersTable_->setItem(i, 1, new QTableWidgetItem(QString::fromStdString(u.displayName)));
        rbacUsersTable_->setItem(i, 2, new QTableWidgetItem(roleLabel(u.role)));
        rbacUsersTable_->setItem(
            i, 3, new QTableWidgetItem(u.enabled ? ct::i18n::tr("Enable") : ct::i18n::tr("Disabled")));
        rbacUsersTable_->setItem(
            i, 4,
            new QTableWidgetItem(u.mustChangePassword ? ct::i18n::tr("Must change on first sign-in")
                                                      : ct::i18n::tr("Normal")));
    }
    refreshPluginsPage();
    if (imagePage_) imagePage_->refreshFromRuntime();
}

void SettingsDialog::refreshPluginsPage() {
    if (!pluginsTable_) return;
    auto &mgr = plugins::PluginManager::instance();
    const bool isAdmin =
        runtime_ && runtime_->auth().hasPermission(security::Permission::ManagePlugins);
    if (pluginRestartBanner_) {
        pluginRestartBanner_->setVisible(mgr.restartRequired());
    }
    if (pluginRoleNotice_) {
        pluginRoleNotice_->setText(
            isAdmin
                ? ct::i18n::tr("Admin mode: select a plugin to enable or disable (changes apply on next CTStudio startup).")
                : ct::i18n::tr("Only Admin accounts can enable or disable plugins; current account is read-only."));
    }

    const auto list = mgr.records();
    const QSignalBlocker blockTable(pluginsTable_);
    pluginsTable_->setRowCount(static_cast<int>(list.size()));
    for (int i = 0; i < static_cast<int>(list.size()); ++i) {
        const auto &r = list[static_cast<std::size_t>(i)];
        auto *nameItem = new QTableWidgetItem(r.name);
        nameItem->setData(Qt::UserRole, r.id);
        nameItem->setToolTip(r.id + QStringLiteral("\n") + r.libraryPath);
        const QString kindLabel =
            (r.kind == QStringLiteral("detector")) ? ct::i18n::tr("Detector") : ct::i18n::tr("Algorithm");
        const QString verLabel =
            QStringLiteral("%1 (ABI %2.%3)").arg(r.version).arg(r.abiMajor).arg(r.abiMinor);
        QString statusText = plugins::pluginStateLabel(r.state);
        if (mgr.restartRequired() &&
            r.disabledInSettings != (r.state == plugins::PluginState::DisabledByAdmin)) {
            statusText += ct::i18n::tr(" · Restart required");
        }
        pluginsTable_->setItem(i, 0, nameItem);
        pluginsTable_->setItem(i, 1, new QTableWidgetItem(kindLabel));
        pluginsTable_->setItem(i, 2, new QTableWidgetItem(verLabel));
        pluginsTable_->setItem(i, 3, new QTableWidgetItem(statusText));
        pluginsTable_->setItem(i, 4, new QTableWidgetItem(r.message));
    }
    if (!list.empty() && pluginsTable_->currentRow() < 0) {
        pluginsTable_->setCurrentCell(0, 0);
    }
    const bool hasRow = (pluginsTable_->currentRow() >= 0);
    if (pluginEnableBtn_) pluginEnableBtn_->setEnabled(isAdmin && hasRow);
    if (pluginDisableBtn_) pluginDisableBtn_->setEnabled(isAdmin && hasRow);
    if (pluginRescanBtn_) pluginRescanBtn_->setEnabled(isAdmin);
}

QStringList SettingsDialog::detectShortcutConflicts() const {
    QStringList conflicts;
    if (!commands_) return conflicts;

    struct Entry {
        QString id;
        QString title;
        QKeySequence seq;
        QKeySequence defaultSeq;
        bool locked = false;
    };
    QVector<Entry> entries;
    const auto allCmds = commands_->commands();
    entries.reserve(allCmds.size());
    for (const auto &cmd : allCmds) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        const QKeySequence seq =
            locked ? cmd.defaultShortcut : pendingShortcuts_.value(cmd.id, cmd.action->shortcut());
        if (locked && pendingShortcuts_.contains(cmd.id) &&
            pendingShortcuts_.value(cmd.id) != cmd.defaultShortcut) {
            conflicts.append(
                ct::i18n::tr("%1 is a reserved shortcut (%2) and cannot be modified or cleared")
                    .arg(cmd.action->text(),
                         cmd.defaultShortcut.toString(QKeySequence::PortableText)));
        }
        entries.append({cmd.id, cmd.action->text(), seq, cmd.defaultShortcut, locked});
    }

    for (int i = 0; i < entries.size(); ++i) {
        if (entries[i].seq.isEmpty()) continue;
        for (int j = i + 1; j < entries.size(); ++j) {
            if (entries[j].seq.isEmpty()) continue;
            if (!workbench::CommandRegistry::shortcutsConflict(entries[i].seq, entries[j].seq)) {
                continue;
            }
            const QString s1 = entries[i].seq.toString(QKeySequence::PortableText);
            const QString s2 = entries[j].seq.toString(QKeySequence::PortableText);
            if (entries[i].locked || entries[j].locked) {
                const auto &lockedEntry = entries[i].locked ? entries[i] : entries[j];
                const auto &otherEntry = entries[i].locked ? entries[j] : entries[i];
                conflicts.append(
                    ct::i18n::tr("%1 conflicts with reserved shortcut %2 (%3 / %4)")
                        .arg(otherEntry.seq.toString(QKeySequence::PortableText),
                             lockedEntry.seq.toString(QKeySequence::PortableText), otherEntry.title,
                             lockedEntry.title));
            } else if (s1 == s2) {
                conflicts.append(
                    QStringLiteral("%1（%2 / %3）").arg(s1, entries[i].title, entries[j].title));
            } else {
                conflicts.append(ct::i18n::tr("Prefix conflict %1 / %2 (%3 / %4)")
                                     .arg(s1, s2, entries[i].title, entries[j].title));
            }
        }
    }
    return conflicts;
}

void SettingsDialog::refreshShortcutConflictBanner() {
    if (!shortcutConflictLabel_) return;
    const QStringList conflicts = detectShortcutConflicts();
    shortcutConflictLabel_->setVisible(!conflicts.isEmpty());
    if (!conflicts.isEmpty()) {
        shortcutConflictLabel_->setText(
            QCoreApplication::translate("CtStudio", "Shortcut conflict: %1")
                .arg(conflicts.join(QStringLiteral("; "))));
    } else {
        shortcutConflictLabel_->clear();
    }
}

void SettingsDialog::populateShortcutsTable(const QString &filter) {
    if (!shortcutTable_) return;
    shortcutTable_->setRowCount(0);
    if (!commands_) {
        shortcutTable_->setRowCount(1);
        shortcutTable_->setItem(
            0, 1,
            new QTableWidgetItem(
                QCoreApplication::translate("CtStudio", "Not connected to command registry")));
        return;
    }
    const QString needle = filter.trimmed().toLower();

    for (const auto &cmd : commands_->commands()) {
        if (!cmd.action) continue;
        const bool locked = commands_->isShortcutLocked(cmd.id);
        if (locked) {
            pendingShortcuts_.insert(cmd.id, cmd.defaultShortcut);
        }
        const QString title = cmd.action->text();
        const QString cat = cmd.page + QStringLiteral(" / ") + cmd.group;
        if (!shortcutCategory_.isEmpty() && cat != shortcutCategory_) continue;
        if (!needle.isEmpty() && !title.toLower().contains(needle) &&
            !cat.toLower().contains(needle) && !cmd.id.toLower().contains(needle)) {
            continue;
        }
        const int row = shortcutTable_->rowCount();
        shortcutTable_->insertRow(row);
        auto *catItem = new QTableWidgetItem(cat);
        catItem->setFlags(catItem->flags() & ~Qt::ItemIsEditable);
        auto *titleItem = new QTableWidgetItem(title);
        titleItem->setFlags(titleItem->flags() & ~Qt::ItemIsEditable);
        if (locked) {
            titleItem->setToolTip(ct::i18n::tr("Reserved shortcut; cannot be modified or cleared"));
        }
        shortcutTable_->setItem(row, 0, catItem);
        shortcutTable_->setItem(row, 1, titleItem);

        auto *edit = new QKeySequenceEdit(
            locked ? cmd.defaultShortcut : pendingShortcuts_.value(cmd.id), shortcutTable_);
        edit->setObjectName(QStringLiteral("ShortcutEdit_") + cmd.id);
        edit->setMaximumSequenceLength(2);
        if (auto *le = edit->findChild<QLineEdit *>()) {
            le->setPlaceholderText(ct::i18n::tr("Press shortcut..."));
        }
        const QString cmdId = cmd.id;
        if (locked) {
            edit->setEnabled(false);
            edit->setToolTip(ct::i18n::tr("Reserved shortcut; cannot be modified or cleared"));
        } else {
            connect(edit, &QKeySequenceEdit::keySequenceChanged, this,
                    [this, cmdId](const QKeySequence &seq) {
                        pendingShortcuts_.insert(cmdId, seq);
                        refreshShortcutConflictBanner();
                    });
        }
        shortcutTable_->setCellWidget(row, 2, edit);

        auto *clearBtn = new QPushButton(
            locked ? QCoreApplication::translate("CtStudio", "Locked")
                   : QCoreApplication::translate("CtStudio", "Clear"),
            shortcutTable_);
        clearBtn->setObjectName(QStringLiteral("ShortcutClear_") + cmd.id);
        clearBtn->setProperty("variant", QStringLiteral("secondary"));
        clearBtn->setProperty("sizeVariant", QStringLiteral("compact"));
        ui::repolishWidget(clearBtn);
        if (locked) {
            clearBtn->setEnabled(false);
            clearBtn->setToolTip(ct::i18n::tr("Reserved shortcut; cannot be modified or cleared"));
        } else {
            connect(clearBtn, &QPushButton::clicked, this, [this, cmdId, edit]() {
                edit->clear();
                pendingShortcuts_.insert(cmdId, QKeySequence());
                refreshShortcutConflictBanner();
            });
        }
        shortcutTable_->setCellWidget(row, 3, clearBtn);
    }
    refreshShortcutConflictBanner();
}

} // namespace ct
