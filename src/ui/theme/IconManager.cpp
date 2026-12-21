#include "ui/theme/IconManager.h"
#include "ui/theme/ThemeManager.h"

#include <QAbstractButton>
#include <QAction>
#include <QApplication>
#include <QCache>
#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QGuiApplication>
#include <QIconEngine>
#include <QImage>
#include <QPainter>
#include <QSvgRenderer>

#include <algorithm>
#include <cmath>
#include <QFile>
#include <QJsonDocument>
#include <QJsonObject>

namespace ct {
namespace {

QCache<QString, QPixmap> &iconPixmapCache() {
    static QCache<QString, QPixmap> cache(1024);
    static bool cleanupRegistered = false;
    if (!cleanupRegistered && QCoreApplication::instance()) {
        cleanupRegistered = true;
        qAddPostRoutine([]() { iconPixmapCache().clear(); });
    }
    return cache;
}

QColor functionalColor(const QString &name, bool dark, QColor fallback) {
    static const auto palette = [] {
        QFile file(QStringLiteral(":/ct/design/design-tokens.json"));
        if (!file.open(QIODevice::ReadOnly)) return QJsonObject{};
        return QJsonDocument::fromJson(file.readAll()).object().value(QStringLiteral("iconColors")).toObject();
    }();
    static const auto roles = [] {
        QHash<QString, QString> map;
        const auto add = [&](const char *role, const char *names) {
            for (const auto &item : QString::fromLatin1(names).split(QLatin1Char(' ')))
                map.insert(item, QString::fromLatin1(role));
        };
        add("file", "archive document document_bullet_list document_table folder_open new open save save_copy bookmark_multiple");
        add("image", "add subtract zoom_in zoom_out image image_edit image_multiple resize_image brightness_high brightness_low eye search data_histogram full_screen_maximize");
        add("enhance", "image_sparkle sparkle filter photo_filter wand color image_shadow");
        add("restore", "merge arrow_sync puzzle_piece slide_grid data_area");
        add("measure", "circle circle_line draw_shape eraser hand_draw my_location oval pentagon rectangle_landscape ruler shapes triangle data_line data_trending");
        add("device", "plug_connected pulse flash shield key lock_closed lock_open scan_dash person_swap");
        add("start", "play checkmark_circle");
        add("stop", "stop error_circle sign_out plug_disconnected");
        add("file", "warning");
        return map;
    }();
    const auto role = roles.value(name.section(QLatin1Char('.'), 0, 0), QStringLiteral("workspace"));
    const QColor base(palette.value(role).toString());
    if (!base.isValid() || ui::ThemeManager::instance().activeThemeKey().contains(
            QStringLiteral("contrast"), Qt::CaseInsensitive)) return fallback;
    return dark ? base.lighter(145) : base.darker(115);
}

class SvgTintedIconEngine final : public QIconEngine {
public:
    SvgTintedIconEngine(QString path16,
                        QString path20,
                        QString path24,
                        int preferredSize,
                        bool preserveColors,
                        QColor normalColor,
                        QColor activeColor,
                        QColor selectedColor,
                        QColor disabledColor)
        : path16_(std::move(path16))
        , path20_(std::move(path20))
        , path24_(std::move(path24))
        , preferredSize_(preferredSize)
        , preserveColors_(preserveColors)
        , normalColor_(normalColor)
        , activeColor_(activeColor)
        , selectedColor_(selectedColor)
        , disabledColor_(disabledColor) {}

    QSize actualSize(const QSize &size, QIcon::Mode, QIcon::State) override {
        return size;
    }

    bool isNull() override {
        return path16_.isEmpty() && path20_.isEmpty() && path24_.isEmpty();
    }

    QString key() const override {
        return QStringLiteral("ct_svg_tinted");
    }

    QIconEngine *clone() const override {
        return new SvgTintedIconEngine(*this);
    }

    void paint(QPainter *painter, const QRect &rect,
               QIcon::Mode mode, QIcon::State) override {
        if (!painter || rect.isEmpty()) return;
        const qreal dpr = painter->device()
                              ? qMax<qreal>(1.0, painter->device()->devicePixelRatioF())
                              : 1.0;
        const int physW = std::max(1, qRound(rect.width() * dpr));
        const int physH = std::max(1, qRound(rect.height() * dpr));
        const int logicalExtent = std::max(rect.width(), rect.height());
        const QPixmap pm = renderCached(logicalExtent, physW, physH, dpr, mode);
        if (!pm.isNull()) {
            painter->drawPixmap(rect, pm);
        }
    }

    QPixmap pixmap(const QSize &size, QIcon::Mode mode, QIcon::State state) override {
        return scaledPixmap(size, mode, state, 1.0);
    }

    QPixmap scaledPixmap(const QSize &size, QIcon::Mode mode,
                         QIcon::State, qreal scale) override {
        if (size.isEmpty()) return {};
        const qreal effectiveScale = qMax<qreal>(1.0, scale);
#if QT_VERSION >= QT_VERSION_CHECK(6, 8, 0)
        // Since Qt 6.8, QIcon::pixmap(logicalSize, dpr) passes logical size here.
        const int logicalExtent = std::max(size.width(), size.height());
        const int physW = std::max(1, qRound(size.width() * effectiveScale));
        const int physH = std::max(1, qRound(size.height() * effectiveScale));
#else
        const int physW = std::max(1, size.width());
        const int physH = std::max(1, size.height());
        const int logicalExtent =
            std::max(1, qRound(std::max(physW, physH) / effectiveScale));
#endif
        return renderCached(logicalExtent, physW, physH, effectiveScale, mode);
    }

    void virtual_hook(int id, void *data) override {
        if (id == QIconEngine::ScaledPixmapHook && data) {
            auto *arg = static_cast<ScaledPixmapArgument *>(data);
            arg->pixmap = scaledPixmap(arg->size, arg->mode, arg->state, arg->scale);
            return;
        }
        QIconEngine::virtual_hook(id, data);
    }

private:
    const QString &pickPath(int logicalExtent) const {
        const int target = std::max(preferredSize_, logicalExtent);
        if (target <= 16 && !path16_.isEmpty()) return path16_;
        if (target <= 20 && !path20_.isEmpty()) return path20_;
        if (!path24_.isEmpty()) return path24_;
        if (!path20_.isEmpty()) return path20_;
        return path16_;
    }

    QColor colorForMode(QIcon::Mode mode) const {
        switch (mode) {
        case QIcon::Disabled:
            return disabledColor_;
        case QIcon::Selected:
            return selectedColor_;
        case QIcon::Active:
            return activeColor_;
        case QIcon::Normal:
        default:
            return normalColor_;
        }
    }

    QPixmap renderCached(int logicalExtent, int physW, int physH,
                         qreal scale, QIcon::Mode mode) const {
        const QString &path = pickPath(logicalExtent);
        if (path.isEmpty()) return {};
        const QColor tint = colorForMode(mode);
        const quint32 tintRgba = preserveColors_ && mode != QIcon::Disabled ? 0u : static_cast<quint32>(tint.rgba());
        const QString key = QStringLiteral("%1|%2x%3|%4|%5")
                                .arg(path)
                                .arg(physW)
                                .arg(physH)
                                .arg(qRound(scale * 100.0))
                                .arg(tintRgba, 8, 16, QLatin1Char('0'));
        auto &cache = iconPixmapCache();
        if (const QPixmap *hit = cache.object(key)) {
            return *hit;
        }

        QSvgRenderer renderer(path);
        if (!renderer.isValid()) return {};

        QImage img(physW, physH, QImage::Format_ARGB32_Premultiplied);
        img.fill(Qt::transparent);
        {
            QPainter painter(&img);
            painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
            const QSizeF defSz = renderer.defaultSize();
            QRectF target(0.0, 0.0, physW, physH);
            if (!defSz.isEmpty()) {
                const QSizeF fitted = defSz.scaled(target.size(), Qt::KeepAspectRatio);
                target = QRectF((physW - fitted.width()) * 0.5,
                                (physH - fitted.height()) * 0.5,
                                fitted.width(),
                                fitted.height());
            }
            renderer.render(&painter, target);
            if (!preserveColors_ || mode == QIcon::Disabled) {
                painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
                painter.fillRect(img.rect(), tint);
            }
        }
        QPixmap pm = QPixmap::fromImage(img);
        pm.setDevicePixelRatio(scale);
        cache.insert(key, new QPixmap(pm));
        return pm;
    }

    QString path16_;
    QString path20_;
    QString path24_;
    int preferredSize_ = 20;
    bool preserveColors_ = false;
    QColor normalColor_;
    QColor activeColor_;
    QColor selectedColor_;
    QColor disabledColor_;
};

} // namespace

IconManager &IconManager::instance() {
    static IconManager manager;
    return manager;
}

QString IconManager::iconDirectory() const {
    return QStringLiteral(":/icons/fluent");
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
    const QString custom = QStringLiteral(":/ct/%1_color.svg").arg(name);
    if (QFile::exists(custom)) {
        pathCache_.insert(cacheKey, custom);
        return custom;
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
    const qreal scale = qMax<qreal>(1.0, dpr);
    const int pixels = std::max(1, qRound(size * scale));
    QImage img(pixels, pixels, QImage::Format_ARGB32_Premultiplied);
    img.fill(Qt::transparent);
    {
        QPainter painter(&img);
        painter.setRenderHints(QPainter::Antialiasing | QPainter::SmoothPixmapTransform, true);
        renderer.render(&painter, QRectF(0, 0, pixels, pixels));
        if (!preserveColors) {
            painter.setCompositionMode(QPainter::CompositionMode_SourceIn);
            painter.fillRect(img.rect(), tint);
        }
    }
    QPixmap pixmap = QPixmap::fromImage(img);
    pixmap.setDevicePixelRatio(scale);
    return pixmap;
}

QIcon IconManager::icon(const QString &name, int size, qreal dpr) {
    Q_UNUSED(dpr);
    const QString themeKey = ui::ThemeManager::instance().activeThemeKey();
    const QString key = QStringLiteral("%1|%2|%3|%4")
                            .arg(name).arg(size).arg(dark_ ? 1 : 0).arg(themeKey);
    if (const auto it = cache_.constFind(key); it != cache_.cend()) {
        return it.value();
    }
    const QString basePath = findPath(name, size);
    if (basePath.isEmpty()) return {};
    if (!QSvgRenderer(basePath).isValid()) return {};
    const QString p16 = findPath(name, 16);
    const QString p20 = findPath(name, 20);
    const QString p24 = findPath(name, 24);
    const bool preserveColors = basePath.endsWith(QStringLiteral("_color.svg"))
        && !themeKey.contains(QStringLiteral("contrast"), Qt::CaseInsensitive);
    const auto &tokens = theme::tokens(dark_);
    const QColor normal = functionalColor(name, dark_, tokens.text);
    const QColor active = dark_ ? normal.lighter(115) : normal.darker(125);
    const QColor selected = tokens.accent;
    const QColor disabled = tokens.disabledText;

    QIcon result(new SvgTintedIconEngine(
        p16.isEmpty() ? basePath : p16,
        p20.isEmpty() ? basePath : p20,
        p24.isEmpty() ? basePath : p24,
        size,
        preserveColors,
        normal,
        active,
        selected,
        disabled));
    cache_.insert(key, result);
    return result;
}

QIcon IconManager::iconOnPrimary(const QString &name, int size, qreal dpr) {
    Q_UNUSED(dpr);
    const QString themeKey = ui::ThemeManager::instance().activeThemeKey();
    const QString key = QStringLiteral("%1|%2|%3|%4|primary")
                            .arg(name).arg(size).arg(dark_ ? 1 : 0).arg(themeKey);
    if (const auto it = cache_.constFind(key); it != cache_.cend()) {
        return it.value();
    }
    const QString basePath = findPath(name, size);
    if (basePath.isEmpty()) return {};
    if (!QSvgRenderer(basePath).isValid()) return {};
    const QString p16 = findPath(name, 16);
    const QString p20 = findPath(name, 20);
    const QString p24 = findPath(name, 24);
    const auto &tokens = theme::tokens(dark_);
    const QColor fg = tokens.actionText.isValid() ? tokens.actionText : tokens.text;
    const QColor disabled = tokens.disabledText;

    QIcon result(new SvgTintedIconEngine(
        p16.isEmpty() ? basePath : p16,
        p20.isEmpty() ? basePath : p20,
        p24.isEmpty() ? basePath : p24,
        size,
        false,
        fg,
        fg,
        fg,
        disabled));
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
    const auto apply = [this, button, name, size]() {
        const bool onPrimary = button->property("variant").toString() == QStringLiteral("primary");
        button->setIcon(onPrimary ? iconOnPrimary(name, size, button->devicePixelRatioF())
                                  : icon(name, size, button->devicePixelRatioF()));
    };
    apply();
    connect(this, &IconManager::iconsChanged, button, apply);
}

void IconManager::bindDynamic(QAbstractButton *button, const QString &name, int size) {
    if (!button) return;
    const bool onPrimary = button->property("variant").toString() == QStringLiteral("primary");
    const QString stateKey = QStringLiteral("%1|%2|%3|%4")
                                 .arg(name).arg(size).arg(onPrimary ? 1 : 0)
                                 .arg(ui::ThemeManager::instance().activeThemeKey());
    if (!button->property("_ctDynamicIconConnected").toBool()) {
        button->setProperty("_ctDynamicIconConnected", true);
        connect(this, &IconManager::iconsChanged, button, [this, button]() {
            const QString curName = button->property("_ctDynamicIconName").toString();
            const int curSize = button->property("_ctDynamicIconSize").toInt();
            button->setProperty("_ctDynamicIconKey", QString());
            if (curName.isEmpty()) {
                button->setIcon(QIcon());
            } else {
                bindDynamic(button, curName, curSize > 0 ? curSize : 16);
            }
        });
    }
    if (button->property("_ctDynamicIconKey").toString() == stateKey) {
        return;
    }
    button->setProperty("_ctDynamicIconName", name);
    button->setProperty("_ctDynamicIconSize", size);
    button->setProperty("_ctDynamicIconKey", stateKey);
    if (name.isEmpty()) {
        button->setIcon(QIcon());
    } else {
        button->setIcon(onPrimary ? iconOnPrimary(name, size, button->devicePixelRatioF())
                                  : icon(name, size, button->devicePixelRatioF()));
    }
}

void IconManager::refresh() {
    cache_.clear();
    iconPixmapCache().clear();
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
