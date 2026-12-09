#include <workbench/Services.h>

#include <QApplication>
#include <QDir>
#include <QFile>
#include <QGuiApplication>
#include <QPainter>
#include <QPalette>
#include <QScreen>
#include <QSvgRenderer>
#include <QSystemTrayIcon>
#include <QStyleHints>
#include <QStyle>
#include <QTimer>

namespace workbench {

Appearance::Appearance(QObject *parent) : QObject(parent) {}

void Appearance::setThemeMode(ThemeMode mode) {
    if (mode_ == mode) return;
    mode_ = mode;
    emit changed();
}

void Appearance::setAccent(QColor color) {
    if (!color.isValid() || accent_ == color) return;
    accent_ = color;
    emit changed();
}

void Appearance::setAppearance(ThemeMode mode, QColor accent) {
    const bool modeChanged = (mode_ != mode);
    const bool accentChanged = accent.isValid() && (accent_ != accent);
    if (!modeChanged && !accentChanged) return;
    mode_ = mode;
    if (accent.isValid()) accent_ = accent;
    emit changed();
}

bool Appearance::isDark() const {
    if (mode_ == ThemeMode::Dark) return true;
    if (mode_ == ThemeMode::Light) return false;
    return QGuiApplication::styleHints()->colorScheme() == Qt::ColorScheme::Dark;
}

void Appearance::apply(QApplication &application) {
    const bool dark = isDark();
    QPalette palette = application.palette();
    palette.setColor(QPalette::Window, dark ? QColor("#12161E") : QColor("#E9EDF4"));
    palette.setColor(QPalette::Base, dark ? QColor("#171C26") : QColor("#FFFFFF"));
    palette.setColor(QPalette::Text, dark ? QColor("#F1F5F9") : QColor("#0F172A"));
    palette.setColor(QPalette::WindowText, dark ? QColor("#F1F5F9") : QColor("#0F172A"));
    palette.setColor(QPalette::PlaceholderText,
                     dark ? QColor("#64748B") : QColor("#64748B"));
    palette.setColor(QPalette::Button, dark ? QColor("#222938") : QColor("#FFFFFF"));
    palette.setColor(QPalette::ButtonText, dark ? QColor("#F1F5F9") : QColor("#0F172A"));
    palette.setColor(QPalette::Highlight, accent_);
    palette.setColor(QPalette::HighlightedText, Qt::white);
    application.setPalette(palette);
}

IconProvider::IconProvider(QString rootDirectory)
    : root_(std::move(rootDirectory)) {}

void IconProvider::setRootDirectory(QString directory) {
    root_ = std::move(directory);
}

QIcon IconProvider::icon(const QString &relativeName, QSize size, QColor color) const {
    if (root_.isEmpty() || relativeName.isEmpty() || !size.isValid() ||
        relativeName.contains(QStringLiteral("..")) ||
        QDir::isAbsolutePath(relativeName)) return {};
    QFile file(QDir(root_).filePath(relativeName));
    if (!file.open(QIODevice::ReadOnly)) return {};
    QByteArray svg = file.readAll();
    if (color.isValid())
        svg.replace("currentColor", color.name(QColor::HexRgb).toUtf8());
    QSvgRenderer renderer(svg);
    if (!renderer.isValid()) return {};
    const qreal ratio = QGuiApplication::primaryScreen()
        ? QGuiApplication::primaryScreen()->devicePixelRatio() : 1.0;
    QPixmap pixmap(QSize(qRound(size.width() * ratio),
                         qRound(size.height() * ratio)));
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(ratio);
    QPainter painter(&pixmap);
    painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
    renderer.render(&painter);
    return QIcon(pixmap);
}

NotificationService::NotificationService(QString applicationName, QObject *parent)
    : QObject(parent), applicationName_(std::move(applicationName)) {
    if (!QSystemTrayIcon::isSystemTrayAvailable()) return;
    ownedTray_ = new QSystemTrayIcon(this);
    ownedTray_->setToolTip(applicationName_);
    if (auto *app = qobject_cast<QApplication *>(QApplication::instance()))
        ownedTray_->setIcon(app->style()->standardIcon(QStyle::SP_ComputerIcon));
}

NotificationService::~NotificationService() {
    if (hideTimer_) hideTimer_->stop();
    if (ownedTray_) ownedTray_->hide();
}

void NotificationService::setIcon(const QIcon &icon) {
    if (ownedTray_ && !icon.isNull()) ownedTray_->setIcon(icon);
}

void NotificationService::setExternalTrayIcon(QSystemTrayIcon *tray) {
    externalTray_ = tray;
    if (externalTray_) {
        if (hideTimer_) hideTimer_->stop();
        if (ownedTray_) ownedTray_->hide();
    }
}

bool NotificationService::isAvailable() const {
    return (externalTray_ || ownedTray_) && QSystemTrayIcon::supportsMessages();
}

bool NotificationService::warn(const QString &title, const QString &message) {
    return enabled_ && deliver(title, message);
}

bool NotificationService::testNotification(const QString &title, const QString &message) {
    return deliver(title, message);
}

bool NotificationService::deliver(const QString &title, const QString &message) {
    if (!isAvailable()) return false;
    if (externalTray_) {
        if (!externalTray_->isVisible()) externalTray_->show();
        externalTray_->showMessage(title, message, QSystemTrayIcon::Warning, 7000);
        return true;
    }
    if (!hideTimer_) {
        hideTimer_ = new QTimer(this);
        hideTimer_->setSingleShot(true);
        connect(hideTimer_, &QTimer::timeout, this, [this]() {
            if (ownedTray_) ownedTray_->hide();
        });
    }
    if (!ownedTray_->isVisible()) ownedTray_->show();
    ownedTray_->showMessage(title, message, QSystemTrayIcon::Warning, 7000);
    hideTimer_->start(8000);
    return true;
}

} // namespace workbench
