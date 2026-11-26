#pragma once

#include <QObject>
#include <QString>
#include <QPointer>
#include <workbench/Services.h>

namespace ct {

class NotificationManager final : public QObject {
    Q_OBJECT
public:
    static NotificationManager &instance();
    void bind(workbench::NotificationService &service);
    void syncPreferences();
    void shutdown();
    bool notify(const QString &title, const QString &message, bool test = false);
    bool isAvailable() const;
private:
    NotificationManager() = default;
    QPointer<workbench::NotificationService> service_;
};

} // namespace ct
