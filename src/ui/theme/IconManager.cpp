#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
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
    const int bucket = size <= 16 ? 16 : size <= 20 ? 20 : 24;
    const QString cacheKey = name + QLatin1Char('|') + QString::number(bucket);
    if (const auto it = pathCache_.constFind(cacheKey); it != pathCache_.cend()) {
        return it.value();
    }
    const QDir directory(iconDirectory());
    QString resolved;
    if (name.endsWith(QStringLiteral(".svg"))) {
        const QString path = directory.filePath(name);
        if (QFileInfo::exists(path)) resolved = path;
    } else {
        const QStringList candidates = {
            QStringLiteral("%1_%2_regular.svg").arg(name).arg(bucket),
            QStringLiteral("%1_20_regular.svg").arg(name),
            QStringLiteral("%1_24_regular.svg").arg(name),
            QStringLiteral("%1_16_regular.svg").arg(name),
            name + QStringLiteral(".svg")};
        for (const auto &candidate : candidates) {
            const QString path = directory.filePath(candidate);
            if (QFileInfo::exists(path)) {
                resolved = path;
                break;
            }
        }
    }
    pathCache_.insert(cacheKey, resolved);
    return resolved;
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
    const qreal scale = qMax<qreal>(1.0, dpr > 0 ? dpr : (qGuiApp ? qGuiApp->devicePixelRatio() : 1.0));
    const QString themeKey = ui::ThemeManager::instance().activeThemeKey();
    const QString key = QStringLiteral("%1|%2|%3|%4|%5")
                            .arg(name).arg(size).arg(qRound(scale * 100.0)).arg(dark_ ? 1 : 0).arg(themeKey);
    if (const auto it = cache_.constFind(key); it != cache_.cend()) {
        return it.value();
    }
    const QString path = findPath(name, size);
    if (path.isEmpty()) return {};
    QSvgRenderer renderer(path);
    if (!renderer.isValid()) return {};
    const bool preserveColors = path.endsWith(QStringLiteral("_color.svg"));
    const auto &tokens = theme::tokens(dark_);
    const QColor normal = tokens.text;
    const QColor active = tokens.text;
    const QColor selected = tokens.accent;
    const QColor disabled = tokens.disabledText;

    const auto tintPixmap = [size](const QPixmap &base, const QColor &tint) {
        QPixmap copy = base;
        QPainter painter(&copy);
        painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
        painter.fillRect(QRectF(0, 0, size, size), tint);
        return copy;
    };

    const int pixels = std::max(1, qRound(size * scale));
    QPixmap base(pixels, pixels);
    base.fill(Qt::transparent);
    base.setDevicePixelRatio(scale);
    {
        QPainter painter(&base);
        renderer.render(&painter, QRectF(0, 0, size, size));
    }
    QIcon result;
    if (preserveColors) {
        result.addPixmap(base, QIcon::Normal);
        result.addPixmap(base, QIcon::Active);
        result.addPixmap(base, QIcon::Selected);
        result.addPixmap(base, QIcon::Disabled);
    } else {
        result.addPixmap(tintPixmap(base, normal), QIcon::Normal);
        result.addPixmap(tintPixmap(base, active), QIcon::Active);
        result.addPixmap(tintPixmap(base, selected), QIcon::Selected);
        result.addPixmap(tintPixmap(base, disabled), QIcon::Disabled);
    }
    cache_.insert(key, result);
    return result;
}

void IconManager::bind(QAction *action, const QString &name, int size) {
    if (!action) return;
    const qreal dpr = qGuiApp ? qMax<qreal>(1.0, qGuiApp->devicePixelRatio()) : 1.0;
    action->setIcon(icon(name, size, dpr));
    connect(this, &IconManager::iconsChanged, action,
            [this, action, name, size]() {
                const qreal currentDpr =
                    qGuiApp ? qMax<qreal>(1.0, qGuiApp->devicePixelRatio()) : 1.0;
                action->setIcon(icon(name, size, currentDpr));
            });
}

void IconManager::bind(QAbstractButton *button, const QString &name, int size) {
    if (!button) return;
    button->setIcon(icon(name, size, button->devicePixelRatioF()));
    connect(this, &IconManager::iconsChanged, button,
            [this, button, name, size]() {
                button->setIcon(icon(name, size, button->devicePixelRatioF()));
            });
}

void IconManager::refresh() {
    cache_.clear();
    emit iconsChanged();
}

void IconManager::setDark(bool dark) {
    if (dark_ == dark) return;
    dark_ = dark;
    emit iconsChanged();
}

void IconManager::syncTheme(bool dark, bool forceEmit) {
    const bool changed = (dark_ != dark) || forceEmit;
    dark_ = dark;
    if (changed) {
        emit iconsChanged();
    }
}

} // namespace ct
