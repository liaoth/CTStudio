#pragma once

#include <QDialog>
#include <QString>

class QLabel;
class QLineEdit;
class QPushButton;
class QWidget;

namespace ct::security {
class UserAuthService;
}

namespace ct::ui {

// Interactive RBAC login / unlock / forced password-change dialog.
class LoginDialog final : public QDialog {
    Q_OBJECT
public:
    explicit LoginDialog(security::UserAuthService *auth,
                         bool changePasswordOnly = false,
                         QWidget *parent = nullptr);

    QString loggedInUserId() const;

public slots:
    void reject() override;

protected:
    void showEvent(QShowEvent *event) override;

private slots:
    void handleLogin();
    void handleChangePassword();

private:
    void buildUi();
    void enterPasswordChangeMode(const QString &userId, const QString &currentPw, bool forced);
    void showError(const QString &text);
    void clearError();

    security::UserAuthService *auth_ = nullptr;
    bool changePasswordOnly_ = false;
    bool inPasswordChangeMode_ = false;

    QLabel *titleLabel_ = nullptr;
    QLabel *subtitleLabel_ = nullptr;
    QLabel *errorBanner_ = nullptr;

    QWidget *loginPane_ = nullptr;
    QLineEdit *userEdit_ = nullptr;
    QLineEdit *passwordEdit_ = nullptr;
    QPushButton *loginBtn_ = nullptr;

    QWidget *passwordPane_ = nullptr;
    QLineEdit *oldPwEdit_ = nullptr;
    QLineEdit *newPwEdit_ = nullptr;
    QLineEdit *confirmPwEdit_ = nullptr;
    QPushButton *applyPwBtn_ = nullptr;
    QPushButton *cancelBtn_ = nullptr;

    QString pendingUserId_;
};

} // namespace ct::ui
