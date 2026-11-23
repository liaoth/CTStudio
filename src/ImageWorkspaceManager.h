#pragma once

// Owns the image-window lifecycle on top of an image-only Qt Advanced Docking
// System manager embedded in the central document well.
//
// The manager is the single entry point for image window creation, closing,
// activation, splitting, floating, re-docking and workspace persistence. It
// uses only public ADS APIs. Image content is owned by each ImageWindow; ADS
// only moves the widget, so layout changes never reload pixels.
//
// Image docks live in their own CDockManager. The outer tool-panel manager is
// persisted separately through the shell callbacks, so image operations can
// never resize the right/bottom tool panels.

#include "ImageWindow.h"

#include <QByteArray>
#include <QHash>
#include <QJsonObject>
#include <QList>
#include <QObject>
#include <QPointer>
#include <QSet>
#include <QStringList>
#include <QWidget>

#include <functional>

class QAction;
class QMenu;

namespace ads {
class CDockAreaWidget;
class CDockManager;
class CDockWidget;
} // namespace ads

namespace ct {

class ImageWorkspaceManager final : public QObject {
public:
    struct OpenResult {
        QString id;
        QString error;
        bool ok() const { return !id.isEmpty() && error.isEmpty(); }
    };

    using ShellStateCapture = std::function<QByteArray()>;
    using ShellStateRestore = std::function<bool(const QByteArray &)>;

    explicit ImageWorkspaceManager(ads::CDockManager *dockManager,
                                   QObject *parent = nullptr);
    ~ImageWorkspaceManager() override;

    // ---- creation / queries -------------------------------------------
    QString createImageWindow(const QString &title = QString());
    OpenResult openImageFile(const QString &path,
                             const QString &title = QString());
    QList<OpenResult> openImageFiles(const QStringList &paths);
    OpenResult openSampleImage(int index);
    QList<OpenResult> openAllSampleImages();

    int imageCount() const { return entries_.size(); }
    QStringList imageIds() const;
    QString activeImageId() const { return activeId_; }
    bool activateImage(const QString &id);
    ImageWindow *window(const QString &id) const;
    ads::CDockWidget *dockWidget(const QString &id) const;
    QString imageTitle(const QString &id) const;
    bool isImageDock(ads::CDockWidget *dock) const;

    // ---- closing -------------------------------------------------------
    bool closeImage(const QString &id);
    void closeCurrentImage();
    void closeOtherImages();
    void closeOtherImages(const QString &keepId);
    void closeAllImages(bool includePinned = false);
    int closableImageCount(const QString &excludeId = QString()) const;

    // ---- pin -----------------------------------------------------------
    bool setImagePinned(const QString &id, bool pinned);
    bool isImagePinned(const QString &id) const;
    QStringList pinnedImageIds() const;

    // ---- image tab context menu / file actions ------------------------
    void setImageTabContextMenuBuilder(
        std::function<void(QMenu *, const QString &)> builder);
    bool saveImageAs(const QString &id, QString *error = nullptr);
    bool copyImagePath(const QString &id) const;
    bool openImageFolder(const QString &id) const;

    // ---- layout operations --------------------------------------------
    bool splitImage(const QString &id, Qt::Orientation orientation);
    bool splitCurrentHorizontally();
    bool splitCurrentVertically();
    bool floatCurrentImage();
    bool redockCurrentImage();
    bool mergeCurrentToCentralTabs();
    bool toggleFocusMode();
    void exitFocusMode();
    bool isFocusMode() const { return focusMode_; }

    // The shell supplies the "+" action shown by the active image tab.
    void setImageDockTitleBarActions(const QList<QAction *> &actions);

    // ---- persistence ---------------------------------------------------
    QString defaultLayoutPath() const;
    bool saveWorkspace(const QString &filePath, QString *error = nullptr) const;
    // On success *message is a human-readable summary (including warnings for
    // missing image resources); on failure it is the error text.
    bool restoreWorkspace(const QString &filePath,
                          QString *message = nullptr);
    bool saveToDefaultLocation(QString *error = nullptr) const;
    bool restoreFromDefaultLocation(QString *message = nullptr);
    bool resetToDefaultLayout(QString *message = nullptr);

    // The outer shell (tool docks + central document host) is persisted next
    // to the image layout. Either callback may be empty in unit tests.
    void setShellDockStateCallbacks(ShellStateCapture capture,
                                    ShellStateRestore restore);

    // Captures the current outer tool layout and the empty image layout.
    // "恢复默认布局" restores both and leaves a blank document well.
    void captureDefaultLayout();

    // ---- notifications -------------------------------------------------
    void setActiveImageChanged(std::function<void(const QString &)> callback);
    void setImagesChanged(std::function<void()> callback);

    const QString &lastError() const { return lastError_; }

private:
    bool eventFilter(QObject *watched, QEvent *event) override;
    struct Entry {
        QPointer<ads::CDockWidget> dock;
        QPointer<ImageWindow> window;
    };
    struct SavedImage {
        QString id;
        QString title;
        QJsonObject source;
        QJsonObject view;
        bool pinned = false;
    };

    QString createImageWindowWithId(const QString &id, const QString &title);
    void attachDock(const QString &id, ads::CDockWidget *dock,
                    ImageWindow *window);
    void configureImageTab(const QString &id, ads::CDockWidget *dock);
    void closeImageInternal(const QString &id);
    void refreshTitle(const QString &id);
    void removeEntry(const QString &id);
    void setActive(const QString &id);
    ads::CDockWidget *activeDock() const;
    ads::CDockAreaWidget *centralTargetArea() const;
    ads::CDockAreaWidget *otherImageArea(const QString &excludeId) const;
    void syncPinnedOrderFromTabs(ads::CDockAreaWidget *area);
    void reorderPinnedTabs(ads::CDockAreaWidget *area);
    void schedulePinnedReorder();
    void equalizeSplitPair(ads::CDockAreaWidget *target,
                           ads::CDockAreaWidget *created,
                           const QHash<QWidget *, int> &priorSizes = {});
    void clearPinnedState();
    void ensureVisible(ads::CDockWidget *dock);
    void clampWindow(QWidget *window);
    void clampFloatingWindows();
    void notifyImagesChanged();
    bool fail(QString *error, const QString &message);
    QJsonObject serializeImage(const QString &id) const;

    ads::CDockManager *dockManager_ = nullptr;
    QHash<QString, Entry> entries_;
    QStringList order_;
    QString activeId_;
    QString defaultLayoutPath_;
    QByteArray defaultToolState_;
    QByteArray focusDockState_;
    QString focusedImageId_;
    bool focusMode_ = false;
    QList<QPointer<ads::CDockAreaWidget>> hiddenFocusAreas_;
    QString lastError_;
    QMetaObject::Connection focusConnection_;
    QList<QAction *> titleBarActions_;
    QSet<QString> pinnedIds_;
    QStringList pinnedOrder_;
    bool reorderingPins_ = false;
    bool pinReorderQueued_ = false;
    bool splittingByCommand_ = false;
    std::function<void(QMenu *, const QString &)> contextMenuBuilder_;
    ShellStateCapture shellStateCapture_;
    ShellStateRestore shellStateRestore_;

    std::function<void(const QString &)> activeChanged_;
    std::function<void()> imagesChanged_;
};

} // namespace ct
