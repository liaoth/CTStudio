#include "IconManager.h"
#include "Theme.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QPainter>
#include <QSvgRenderer>

#include <cmath>

namespace ct {

IconManager &IconManager::instance() {
    static IconManager manager;
    return manager;
}

QString IconManager::iconDirectory() const {
    return QDir(QCoreApplication::applicationDirPath()).filePath(
        QStringLiteral("resources/icons/fluent"));
}

QString IconManager::findPath(const QString &name, int size) const {
    if (name.isEmpty() || name.startsWith(QLatin1Char('/')) ||
        name.contains(QLatin1Char('\\')) || name.contains(QLatin1Char(':')) ||
        name.split(QLatin1Char('/')).contains(QStringLiteral(".."))) {
        return {};
    }
    const QDir directory(iconDirectory());
    if (name.endsWith(QStringLiteral(".svg"))) {
        const QString path = directory.filePath(name);
        return QFileInfo::exists(path) ? path : QString();
    }
    const QStringList candidates = {
        QStringLiteral("%1_%2_regular.svg").arg(name).arg(size <= 16 ? 16 : size <= 20 ? 20 : 24),
        QStringLiteral("%1_20_regular.svg").arg(name),
        QStringLiteral("%1_24_regular.svg").arg(name),
        QStringLiteral("%1_16_regular.svg").arg(name),
        name + QStringLiteral(".svg")};
    for (const auto &candidate : candidates) {
        const QString path = directory.filePath(candidate);
        if (QFileInfo::exists(path)) return path;
    }
    return {};
}

bool IconManager::hasIcon(const QString &name, int sourceSize) const {
    return !findPath(name, sourceSize).isEmpty();
}

QPixmap IconManager::render(const QString &path, int size, qreal dpr,
                            const QColor &tint, bool preserveColors) const {
    QSvgRenderer renderer(path);
    if (!renderer.isValid()) return {};
    const int pixels = std::max(1, qRound(size * dpr));
    QPixmap pixmap(pixels, pixels);
    pixmap.fill(Qt::transparent);
    pixmap.setDevicePixelRatio(dpr);
    QPainter painter(&pixmap);
    renderer.render(&painter, QRectF(0, 0, size, size));
    if (!preserveColors) {
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(QRectF(0, 0, size, size), tint);
    }
    return pixmap;
}

QIcon IconManager::icon(const QString &name, int size, qreal dpr) {
    const QString path = findPath(name, size);
    if (path.isEmpty()) return {};
    const QString key = QStringLiteral("%1|%2|%3|%4")
                            .arg(path).arg(size).arg(dpr).arg(dark_);
    if (cache_.contains(key)) return cache_.value(key);
    const bool color = path.endsWith(QStringLiteral("_color.svg"));
    const auto &tokens = theme::tokens(dark_);
    const QColor normal = tokens.secondaryText;
    const QColor active = tokens.text;
    const QColor selected = tokens.accent;
    const QColor disabled = tokens.disabledText;
    QIcon result;
    result.addPixmap(render(path, size, dpr, normal, color), QIcon::Normal);
    result.addPixmap(render(path, size, dpr, active, color), QIcon::Active);
    result.addPixmap(render(path, size, dpr, selected, color), QIcon::Selected);
    result.addPixmap(render(path, size, dpr, disabled, color), QIcon::Disabled);
    cache_.insert(key, result);
    return result;
}

void IconManager::bind(QAction *action, const QString &name, int size) {
    if (!action) return;
    action->setIcon(icon(name, size));
    connect(this, &IconManager::iconsChanged, action,
            [this, action, name, size]() { action->setIcon(icon(name, size)); });
}

void IconManager::bind(QAbstractButton *button, const QString &name, int size) {
    if (!button) return;
    button->setIcon(icon(name, size, button->devicePixelRatioF()));
    connect(this, &IconManager::iconsChanged, button,
            [this, button, name, size]() {
                button->setIcon(icon(name, size, button->devicePixelRatioF()));
            });
}

void IconManager::setDark(bool dark) {
    if (dark_ == dark) return;
    dark_ = dark;
    cache_.clear();
    emit iconsChanged();
}

} // namespace ct
