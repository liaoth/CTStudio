#include "ui/dialogs/LoginDialog.h"

#include "security/UserAuthService.h"
#include "ui/components/UiPrimitives.h"
#include "ui/theme/IconManager.h"

#include <QCoreApplication>
#include <QFormLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QLineEdit>
#include <QPushButton>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>

namespace ct::ui {

LoginDialog::LoginDialog(security::UserAuthService *auth,
                         bool changePasswordOnly,
                         QWidget *parent)
    : QDialog(parent),
      auth_(auth),
      changePasswordOnly_(changePasswordOnly) {
    setObjectName(QStringLiteral("LoginDialog"));
    setWindowTitle(changePasswordOnly ? QCoreApplication::translate("CtStudio", "Change Password")
                                      : QCoreApplication::translate("CtStudio", "Sign In & Switch Role"));
    setModal(true);
    setMinimumWidth(400);
    buildUi();

    if (changePasswordOnly_ && auth_) {
        enterPasswordChangeMode(QString::fromStdString(auth_->currentUserId()),
                                QString(), false);
    } else if (auth_ && auth_->isLocked()) {
        if (titleLabel_) {
            titleLabel_->setText(QCoreApplication::translate("CtStudio", "Session Locked — Authenticate to Unlock"));
        }
        if (userEdit_) {
            userEdit_->setText(QString::fromStdString(auth_->currentUserId()));
        }
        if (passwordEdit_) passwordEdit_->setFocus();
    } else if (userEdit_) {
        userEdit_->setFocus();
    }
}

QString LoginDialog::loggedInUserId() const {
    return pendingUserId_.isEmpty() && auth_
               ? QString::fromStdString(auth_->currentUserId())
               : pendingUserId_;
}

void LoginDialog::buildUi() {
    auto *root = new QVBoxLayout(this);
    ui::bindStandardLayout(root);
    root->setSpacing(12);

    auto *titleRow = new QHBoxLayout();
    titleRow->setContentsMargins(0, 0, 0, 0);
    titleRow->setSpacing(8);
    auto *iconLabel = new QLabel(this);
    iconLabel->setPixmap(IconManager::instance().icon(QStringLiteral("shield"), 22).pixmap(22, 22));
    titleRow->addWidget(iconLabel, 0, Qt::AlignVCenter);

    titleLabel_ = new QLabel(
        changePasswordOnly_ ? QCoreApplication::translate("CtStudio", "Change Sign-In Password")
                            : QCoreApplication::translate("CtStudio", "Sign In or Switch Operator Role"),
        this);
    titleLabel_->setObjectName(QStringLiteral("SettingsPageTitle"));
    titleRow->addWidget(titleLabel_, 1, Qt::AlignVCenter);
    root->addLayout(titleRow);

    subtitleLabel_ = new QLabel(
        QCoreApplication::translate("CtStudio", "Operators can run approved recipes and beam-off; Engineers/Admins can tune, calibrate, and manage permissions."),
        this);
    subtitleLabel_->setObjectName(QStringLiteral("SettingsPageSubtitle"));
    subtitleLabel_->setWordWrap(true);
    root->addWidget(subtitleLabel_);

    errorBanner_ = new QLabel(this);
    errorBanner_->setObjectName(QStringLiteral("DialogErrorBanner"));
    errorBanner_->setWordWrap(true);
    errorBanner_->setVisible(false);
    root->addWidget(errorBanner_);

    // Login / Switch pane
    loginPane_ = new QWidget(this);
    auto *loginForm = new QFormLayout(loginPane_);
    loginForm->setContentsMargins(0, 4, 0, 4);
    loginForm->setSpacing(8);
    loginForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    loginForm->setRowWrapPolicy(QFormLayout::WrapLongRows);

    userEdit_ = new QLineEdit(loginPane_);
    userEdit_->setObjectName(QStringLiteral("LoginUserEdit"));
    userEdit_->setPlaceholderText(QCoreApplication::translate("CtStudio", "e.g. operator / engineer / admin"));
    passwordEdit_ = new QLineEdit(loginPane_);
    passwordEdit_->setObjectName(QStringLiteral("LoginPasswordEdit"));
    passwordEdit_->setEchoMode(QLineEdit::Password);
    passwordEdit_->setPlaceholderText(QCoreApplication::translate("CtStudio", "Enter password"));
    loginForm->addRow(QCoreApplication::translate("CtStudio", "Username"), userEdit_);
    loginForm->addRow(QCoreApplication::translate("CtStudio", "Password"), passwordEdit_);

    auto *hint = new QLabel(
        QCoreApplication::translate("CtStudio", "Built-in demo accounts: operator / engineer / admin (Admin must change password on first sign-in)"),
        loginPane_);
    hint->setObjectName(QStringLiteral("SettingsHint"));
    hint->setWordWrap(true);
    loginForm->addRow(QString(), hint);
    root->addWidget(loginPane_);

    // Password change pane
    passwordPane_ = new QWidget(this);
    auto *pwForm = new QFormLayout(passwordPane_);
    pwForm->setContentsMargins(0, 4, 0, 4);
    pwForm->setSpacing(8);
    pwForm->setFieldGrowthPolicy(QFormLayout::AllNonFixedFieldsGrow);
    pwForm->setRowWrapPolicy(QFormLayout::WrapLongRows);

    oldPwEdit_ = new QLineEdit(passwordPane_);
    oldPwEdit_->setObjectName(QStringLiteral("LoginOldPasswordEdit"));
    oldPwEdit_->setEchoMode(QLineEdit::Password);
    newPwEdit_ = new QLineEdit(passwordPane_);
    newPwEdit_->setObjectName(QStringLiteral("LoginNewPasswordEdit"));
    newPwEdit_->setEchoMode(QLineEdit::Password);
    newPwEdit_->setPlaceholderText(QCoreApplication::translate("CtStudio", "At least 6 characters"));
    confirmPwEdit_ = new QLineEdit(passwordPane_);
    confirmPwEdit_->setObjectName(QStringLiteral("LoginConfirmPasswordEdit"));
    confirmPwEdit_->setEchoMode(QLineEdit::Password);
    pwForm->addRow(QCoreApplication::translate("CtStudio", "Current Password"), oldPwEdit_);
    pwForm->addRow(QCoreApplication::translate("CtStudio", "New Password"), newPwEdit_);
    pwForm->addRow(QCoreApplication::translate("CtStudio", "Confirm New Password"), confirmPwEdit_);
    passwordPane_->setVisible(false);
    root->addWidget(passwordPane_);

    // Footer buttons
    auto *footer = new QHBoxLayout();
    footer->setSpacing(8);
    footer->addStretch();

    cancelBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Cancel"), this);
    cancelBtn_->setProperty("variant", QStringLiteral("secondary"));
    connect(cancelBtn_, &QPushButton::clicked, this, &QDialog::reject);
    footer->addWidget(cancelBtn_);

    loginBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Sign In"), this);
    loginBtn_->setObjectName(QStringLiteral("LoginSubmitBtn"));
    loginBtn_->setProperty("variant", QStringLiteral("primary"));
    loginBtn_->setDefault(true);
    connect(loginBtn_, &QPushButton::clicked, this, &LoginDialog::handleLogin);
    footer->addWidget(loginBtn_);

    applyPwBtn_ = new QPushButton(QCoreApplication::translate("CtStudio", "Confirm Password Change"), this);
    applyPwBtn_->setObjectName(QStringLiteral("LoginChangePasswordBtn"));
    applyPwBtn_->setProperty("variant", QStringLiteral("primary"));
    applyPwBtn_->setVisible(false);
    connect(applyPwBtn_, &QPushButton::clicked, this, &LoginDialog::handleChangePassword);
    footer->addWidget(applyPwBtn_);

    root->addLayout(footer);

    connect(passwordEdit_, &QLineEdit::returnPressed, this, &LoginDialog::handleLogin);
    connect(confirmPwEdit_, &QLineEdit::returnPressed, this, &LoginDialog::handleChangePassword);
}

void LoginDialog::showEvent(QShowEvent *event) {
    QDialog::showEvent(event);
    raise();
    activateWindow();
    QTimer::singleShot(0, this, [this]() {
        if (!isVisible()) return;
        QLineEdit *target = nullptr;
        if (inPasswordChangeMode_) {
            target = (oldPwEdit_ && !oldPwEdit_->isReadOnly() && oldPwEdit_->text().isEmpty())
                         ? oldPwEdit_
                         : newPwEdit_;
        } else if (userEdit_ && !userEdit_->text().trimmed().isEmpty() && passwordEdit_) {
            target = passwordEdit_;
        } else {
            target = userEdit_;
        }
        if (target && target->isVisible() && target->isEnabled()) {
            target->setFocus(Qt::ActiveWindowFocusReason);
        }
    });
}

void LoginDialog::reject() {
    if (auth_ && !changePasswordOnly_ && inPasswordChangeMode_) {
        auth_->cancelPendingPasswordChange();
    }
    QDialog::reject();
}

void LoginDialog::enterPasswordChangeMode(const QString &userId,
                                          const QString &currentPw,
                                          bool forced) {
    inPasswordChangeMode_ = true;
    pendingUserId_ = userId;
    clearError();
    loginPane_->setVisible(false);
    loginBtn_->setVisible(false);
    passwordPane_->setVisible(true);
    applyPwBtn_->setVisible(true);
    applyPwBtn_->setDefault(true);

    titleLabel_->setText(
        forced ? QCoreApplication::translate("CtStudio", "First Sign-In Security Policy: Please Change Default Password")
               : QCoreApplication::translate("CtStudio", "Change Password (%1)").arg(userId));
    subtitleLabel_->setText(
        forced ? QCoreApplication::translate("CtStudio", "This Admin account still uses its initial password. Update and confirm it before entering privileged management.")
               : QCoreApplication::translate("CtStudio", "Enter current and new password (at least 6 characters and different from current)."));

    oldPwEdit_->setText(currentPw);
    oldPwEdit_->setReadOnly(!currentPw.isEmpty());
    newPwEdit_->clear();
    confirmPwEdit_->clear();
    if (currentPw.isEmpty()) {
        oldPwEdit_->setFocus();
    } else {
        newPwEdit_->setFocus();
    }
}

void LoginDialog::showError(const QString &text) {
    if (!errorBanner_) return;
    errorBanner_->setText(text);
    errorBanner_->setVisible(true);
    errorBanner_->setProperty("validationState", QStringLiteral("error"));
    ui::repolishWidget(errorBanner_);
}

void LoginDialog::clearError() {
    if (!errorBanner_) return;
    errorBanner_->clear();
    errorBanner_->setVisible(false);
}

void LoginDialog::handleLogin() {
    if (!auth_) {
        reject();
        return;
    }
    clearError();
    const QString uid = userEdit_->text().trimmed();
    const QString pw = passwordEdit_->text();
    if (uid.isEmpty() || pw.isEmpty()) {
        showError(QCoreApplication::translate("CtStudio", "Please enter username and password"));
        return;
    }
    const auto res = auth_->authenticate(uid.toStdString(), pw.toStdString());
    if (!res.ok) {
        QString msg = QString::fromStdString(res.errorMessage);
        if (res.lockedOut && res.remainingLockSeconds > 0) {
            msg += QCoreApplication::translate("CtStudio", " (%1 s remaining)").arg(res.remainingLockSeconds);
        }
        showError(msg);
        return;
    }
    pendingUserId_ = uid;
    if (res.mustChangePassword) {
        enterPasswordChangeMode(uid, pw, true);
        return;
    }
    accept();
}

void LoginDialog::handleChangePassword() {
    if (!auth_) {
        reject();
        return;
    }
    clearError();
    const QString uid = pendingUserId_.isEmpty()
                            ? QString::fromStdString(auth_->currentUserId())
                            : pendingUserId_;
    const QString oldPw = oldPwEdit_->text();
    const QString newPw = newPwEdit_->text();
    const QString confirmPw = confirmPwEdit_->text();
    if (newPw != confirmPw) {
        showError(QCoreApplication::translate("CtStudio", "New passwords do not match"));
        return;
    }
    const auto res = auth_->changePassword(
        uid.toStdString(), oldPw.toStdString(), newPw.toStdString());
    if (!res.ok) {
        showError(QString::fromStdString(res.errorMessage));
        return;
    }
    accept();
}

} // namespace ct::ui
