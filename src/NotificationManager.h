#pragma once

#include <QObject>
#include <QString>

class QSystemTrayIcon;

namespace ct {

class NotificationManager final : public QObject {
    Q_OBJECT
public:
    static NotificationManager &instance();
    void initialize();
    void shutdown();
    bool notify(const QString &title, const QString &message, bool test = false);
    bool isAvailable() const;
private:
    NotificationManager() = default;
    QSystemTrayIcon *tray_ = nullptr;
};

} // namespace ct
