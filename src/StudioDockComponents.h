#pragma once

// Project-specific ADS components: a manager that exposes its drop overlays,
// an image tab with a pin button and a custom context menu, and the factory
// that installs the tab before any dock widget is created.

#include <DockComponentsFactory.h>
#include <DockManager.h>
#include <DockWidgetTab.h>

#include <QString>

#include <functional>

class QContextMenuEvent;
class QEvent;
class QMouseEvent;
class QMenu;
class QPaintEvent;
class QToolButton;
class QVariantAnimation;

namespace ct {

class StudioDockManager final : public ads::CDockManager {
public:
    explicit StudioDockManager(QWidget *parent = nullptr);

    // Used by the UI snapshot to show the image-area compass for evidence.
    ads::CDockOverlay *areaOverlay() const;
};

class StudioDockWidgetTab final : public ads::CDockWidgetTab {
    Q_OBJECT
public:
    explicit StudioDockWidgetTab(ads::CDockWidget *dockWidget);

    void setImageDock(bool imageDock);
    bool isImageDock() const { return imageDock_; }

    void setPinnedState(bool pinned);
    bool isPinned() const { return pinned_; }
    QToolButton *pinButton() const { return pinButton_; }

    void setPinHandler(std::function<bool(const QString &, bool)> handler);
    void setContextMenuBuilder(
        std::function<void(QMenu *, const QString &)> builder);
    void setDoubleClickHandler(std::function<void()> handler);
    void setDragFinishedHandler(std::function<void()> handler);

    QMenu *buildContextMenu(QMenu *menu) override;

protected:
    bool event(QEvent *event) override;
    void contextMenuEvent(QContextMenuEvent *event) override;
    void mouseDoubleClickEvent(QMouseEvent *event) override;
    void mouseReleaseEvent(QMouseEvent *event) override;
    void paintEvent(QPaintEvent *event) override;

private:
    QString imageId() const;
    void updatePinAppearance();

    QToolButton *pinButton_ = nullptr;
    QVariantAnimation *focusAnimation_ = nullptr;
    qreal focusAlpha_ = 0.0;
    bool imageDock_ = false;
    bool pinned_ = false;
    std::function<bool(const QString &, bool)> pinHandler_;
    std::function<void(QMenu *, const QString &)> menuBuilder_;
    std::function<void()> doubleClickHandler_;
    std::function<void()> dragFinishedHandler_;
};

class StudioDockComponentsFactory final : public ads::CDockComponentsFactory {
public:
    ads::CDockWidgetTab *createDockWidgetTab(
        ads::CDockWidget *dockWidget) const override;
};

} // namespace ct
