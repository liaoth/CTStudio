#pragma once

#include "Export.h"

#include <QColor>
#include <QIcon>
#include <QObject>
#include <QPointer>
#include <QString>
#include <QSize>

class QApplication;
class QSystemTrayIcon;
class QTimer;

namespace workbench {

enum class ThemeMode { System, Light, Dark };

class WORKBENCH_WIDGETS_API Appearance final : public QObject {
    Q_OBJECT
public:
    explicit Appearance(QObject *parent = nullptr);
    void setThemeMode(ThemeMode mode);
    void setAccent(QColor color);
    void setAppearance(ThemeMode mode, QColor accent);
    void apply(QApplication &application);
    ThemeMode themeMode() const { return mode_; }
    QColor accent() const { return accent_; }
    bool isDark() const;
signals:
    void changed();
private:
    ThemeMode mode_ = ThemeMode::System;
    QColor accent_ = QColor(QStringLiteral("#4F94FF"));
};

class WORKBENCH_WIDGETS_API IconProvider final {
public:
    explicit IconProvider(QString rootDirectory = {});
    void setRootDirectory(QString directory);
    QString rootDirectory() const { return root_; }
    QIcon icon(const QString &relativeName, QSize size, QColor color = {}) const;
private:
    QString root_;
};

class WORKBENCH_WIDGETS_API NotificationService final : public QObject {
    Q_OBJECT
public:
    explicit NotificationService(QString applicationName, QObject *parent = nullptr);
    ~NotificationService() override;
    void setIcon(const QIcon &icon);
    void setExternalTrayIcon(QSystemTrayIcon *tray);
    void setEnabled(bool enabled) { enabled_ = enabled; }
    bool isEnabled() const { return enabled_; }
    bool isAvailable() const;
    bool warn(const QString &title, const QString &message);
    bool testNotification(const QString &title, const QString &message);
private:
    bool deliver(const QString &title, const QString &message);
    QString applicationName_;
    QSystemTrayIcon *ownedTray_ = nullptr;
    QPointer<QSystemTrayIcon> externalTray_;
    QTimer *hideTimer_ = nullptr;
    bool enabled_ = true;
};

} // namespace workbench
