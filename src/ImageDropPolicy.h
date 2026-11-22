#pragma once

// Release-time guard for image drags.
//
// Images live in their own inner dock manager, so their Docking Compass is
// structurally confined to the document well and can never appear over the
// outer tool panels. The only remaining policy is:
//   * releasing an image tab drag over a tool panel cancels the drag (keeps
//     the original dock layout) instead of floating it;
//   * releasing a single-image pane's tab onto its own pane cancels instead of
//     turning it into a floating window.
// Everything else is handled by ADS's native drop logic.

#include <QObject>
#include <QPoint>
#include <QPointer>

#include <functional>
#include <utility>

class QEvent;
class QTimer;

namespace ads {
class CDockAreaWidget;
class CDockManager;
class CDockWidget;
class CDockWidgetTab;
} // namespace ads

namespace ct {

class ImageDropPolicy final : public QObject {
    Q_OBJECT
public:
    using DockPredicate = std::function<bool(ads::CDockWidget *)>;
    using ToolRegionPredicate = std::function<bool(const QPoint &globalPos)>;

    ImageDropPolicy(ads::CDockManager *imageManager,
                    ToolRegionPredicate isToolRegion, DockPredicate isImageDock,
                    QObject *parent = nullptr);
    ~ImageDropPolicy() override;

    bool isImageDragActive() const { return sessionActive_; }
    void endImageDragSession();
    void setBeforeImageDrag(std::function<void()> callback) {
        beforeImageDrag_ = std::move(callback);
    }
    // Test/snapshot hook: simulate the start of a tab drag without generating
    // a real preview. Production sessions activate from the public ADS drag
    // state getters and the visible drag preview.
    void beginImageDragForTests(ads::CDockWidget *dock);

    // Consumes a left-button release if it must cancel the image drag.
    // Public so tests can exercise the same decision used by eventFilter().
    bool handleRelease(const QPoint &globalPos);

protected:
    bool eventFilter(QObject *watched, QEvent *event) override;

private:
    void activateSession(QObject *source);
    void endSession();
    void startWatchdog();
    void scheduleEnd();
    void onWatchdog();
    bool liveImageDrag() const;
    bool hasVisiblePreview() const;
    ads::CDockAreaWidget *draggedSourceArea(QObject *source) const;
    ads::CDockAreaWidget *areaAt(const QPoint &globalPos) const;
    ads::CDockWidgetTab *draggedImageTab() const;
    bool cancelPreview();

    ads::CDockManager *manager_ = nullptr;
    ToolRegionPredicate isToolRegion_;
    DockPredicate isImageDock_;
    std::function<void()> beforeImageDrag_;
    QPointer<ads::CDockAreaWidget> pressedArea_;
    QPointer<ads::CDockAreaWidget> sourceArea_;
    bool sourceAreaSingleTab_ = false;
    bool sessionActive_ = false;
    qint64 endDeadlineMs_ = 0;
    QTimer *watchdog_ = nullptr;
};

} // namespace ct
