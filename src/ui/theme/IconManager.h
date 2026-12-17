#pragma once

#include <QHash>
#include <QIcon>
#include <QObject>
#include <QPointer>
#include <QString>

class QAction;
class QAbstractButton;

namespace ct {

// Loads the vendored Fluent SVG catalogue from the deployed resources folder.
// Bind actions/buttons so their pixmaps are refreshed when the theme changes.
class IconManager final : public QObject {
    Q_OBJECT
public:
    static IconManager &instance();
    QString iconDirectory() const;
    bool hasIcon(const QString &name, int sourceSize = 20) const;
    QIcon icon(const QString &name, int size = 20, qreal dpr = 0.0);
    QIcon iconOnPrimary(const QString &name, int size = 20, qreal dpr = 0.0);
    void bind(QAction *action, const QString &name, int size = 20);
    void bind(QAbstractButton *button, const QString &name, int size = 20);
    void bindDynamic(QAbstractButton *button, const QString &name, int size = 16);
    void setDark(bool dark);
    void syncTheme(bool dark, bool forceEmit = false);
    void refresh();
    bool isDark() const { return dark_; }

signals:
    void iconsChanged();

private:
    IconManager() = default;
    QString findPath(const QString &name, int size) const;
    QPixmap render(const QString &path, int size, qreal dpr,
                   const QColor &tint, bool preserveColors) const;

    bool dark_ = true;
    mutable QHash<QString, QString> pathCache_;
    QHash<QString, QIcon> cache_;
};

} // namespace ct
