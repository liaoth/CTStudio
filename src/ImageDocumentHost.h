#pragma once

// Central document well.
//
// The main window keeps this widget inside an outer ADS central dock. It hosts
// an image-only inner dock manager, so image layouts can change without ever
// touching the outer tool-panel splitters. When the inner manager has no dock
// areas the well is visually empty; a small "+" button is shown in that state.

#include <QWidget>

class QResizeEvent;
class QToolButton;

namespace ads {
class CDockManager;
class CDockWidget;
} // namespace ads

namespace ct {

class StudioDockManager;

class ImageDocumentHost final : public QWidget {
    Q_OBJECT
public:
    explicit ImageDocumentHost(QWidget *parent = nullptr);

    StudioDockManager *imageDockManager() const { return imageDockManager_; }
    QToolButton *addButton() const { return addButton_; }

    // Shows the "+" button only while the image manager has no dock area.
    void updateEmptyState();

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    StudioDockManager *imageDockManager_ = nullptr;
    QToolButton *addButton_ = nullptr;
};

// Restores the invariant that the outer document-host area contains exactly
// the host dock and refuses tool tabification. Called after restoring the
// outer tool layout; also used by tests for corrupted-state recovery.
void sanitizeDocumentHostArea(ads::CDockManager *toolManager,
                              ads::CDockWidget *hostDock);

} // namespace ct
