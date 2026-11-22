#include "NotificationManager.h"

#include "AppSettings.h"
#include "IconManager.h"

#include <QApplication>
#include <QSystemTrayIcon>

#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace ct {

NotificationManager &NotificationManager::instance() {
    static NotificationManager manager;
    return manager;
}

void NotificationManager::initialize() {
    if (tray_ || !QSystemTrayIcon::isSystemTrayAvailable()) return;
    tray_ = new QSystemTrayIcon(IconManager::instance().icon(QStringLiteral("image"), 20), this);
    tray_->setToolTip(QStringLiteral("CTStudio"));
    tray_->show();
}

void NotificationManager::shutdown() {
    if (!tray_) return;
    tray_->hide();
    delete tray_;
    tray_ = nullptr;
}

bool NotificationManager::isAvailable() const {
    return tray_ && QSystemTrayIcon::supportsMessages();
}

bool NotificationManager::notify(const QString &title, const QString &message, bool test) {
    if (!test && !AppSettings::instance().notificationsEnabled()) return false;
    initialize();
    if (!isAvailable()) return false;
    tray_->showMessage(title, message, QSystemTrayIcon::Warning, 7000);
#ifdef Q_OS_WIN
    if (AppSettings::instance().notificationSound()) MessageBeep(MB_ICONEXCLAMATION);
#endif
    return true;
}

} // namespace ct
