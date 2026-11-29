#include "NotificationManager.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"


#ifdef Q_OS_WIN
#include <windows.h>
#endif

namespace ct {

NotificationManager &NotificationManager::instance() {
    static NotificationManager manager;
    return manager;
}

void NotificationManager::bind(workbench::NotificationService &service) {
    service_ = &service;
    service.setIcon(IconManager::instance().icon(QStringLiteral("image"), 20));
    syncPreferences();
}

void NotificationManager::syncPreferences() {
    if (service_) service_->setEnabled(AppSettings::instance().notificationsEnabled());
}

void NotificationManager::shutdown() { service_.clear(); }

bool NotificationManager::isAvailable() const {
    return service_ && service_->isAvailable();
}

bool NotificationManager::notify(const QString &title, const QString &message, bool test) {
    if (!service_) return false;
    syncPreferences();
    const bool sent = test ? service_->testNotification(title, message)
                           : service_->warn(title, message);
    if (!sent) return false;
#ifdef Q_OS_WIN
    if (AppSettings::instance().notificationSound()) MessageBeep(MB_ICONEXCLAMATION);
#endif
    return true;
}

} // namespace ct
