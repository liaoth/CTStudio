#pragma once

// One independent image window. A single instance owns exactly one ImageCanvas,
// one per-window ImageHistoryStack (Undo/Redo), one async filter runner, and
// one live temporal recursive filter. Moving or floating never reloads the image.

#include "ui/components/ImageCanvas.h"
#include "ImageHistoryStack.h"
#include "ui/dialogs/ImageSaveDialog.h"
#include "processing/ImageFilterFramework.h"

#include <QJsonObject>
#include <QString>
#include <QWidget>

#include <atomic>
#include <functional>
#include <memory>
#include <thread>
#include <vector>

class QLabel;
class QScrollBar;
class QResizeEvent;
class QToolBar;
class QToolButton;

namespace ct {

class ImageWindow final : public QWidget {
public:
    enum class SourceKind { None, File, Sample, LiveStream };

    explicit ImageWindow(QString id, QWidget *parent = nullptr);
    ~ImageWindow() override;

    QString id() const { return id_; }
    bool hasImage() const;
    bool hasError() const { return hasError_; }

    bool openFile(const QString &path, const QString &title = QString(),
                  QString *error = nullptr);
    bool openRawFile(const QString &path, const io::RawImportOptions &opts,
                     const QString &title = QString(), QString *error = nullptr);
    bool openSample(int index, QString *error = nullptr);
    void updateLiveStreamFrame(int width, int height,
                               const std::uint16_t *pixels,
                               int validBits,
                               const QString &streamTitle,
                               const QString &streamMeta);
    bool restoreSource(const QJsonObject &source, QString *error = nullptr);
    QJsonObject sourceDescriptor() const;

    QJsonObject viewStateJson() const;
    void restoreViewState(const QJsonObject &state);

    QString displayTitle() const;
    void setDisplayTitle(const QString &title);
    QString sourcePath() const { return sourcePath_; }
    SourceKind sourceKind() const { return sourceKind_; }
    int sampleIndex() const { return sampleIndex_; }
    QString statusText() const;
    ImageCanvas *canvas() const { return canvas_; }

    // Per-window Undo / Redo API (strictly isolated per ImageWindow!)
    bool undo();
    bool redo();
    bool canUndo() const;
    bool canRedo() const;
    QString undoText() const;
    QString redoText() const;
    ImageHistoryStack &history() { return history_; }

    // Undoable image processing & metrology operations
    bool isFilterRunning() const noexcept { return filterRunning_.load(); }
    void cancelRunningFilter();
    bool applyFilterAsync(
        const QString &algorithmId,
        const proc::FilterParameterMap &params,
        bool applyOnRaw,
        std::function<void(int)> onProgress = {},
        std::function<void(const proc::FilterExecutionResult &)> onFinished = {});
    bool applyMultiFrameRecursiveStackAsync(
        std::vector<cv::Mat> frames,
        const proc::TemporalRecursiveFilter::Options &opts,
        std::function<void(int)> onProgress = {},
        std::function<void(const proc::FilterExecutionResult &)> onFinished = {});
    bool applyFilterSyncForTest(const QString &algorithmId,
                                const proc::FilterParameterMap &params,
                                bool applyOnRaw = true,
                                proc::FilterExecutionResult *outResult = nullptr);

    void resetToRawUndoable();
    void toggleCompareRaw();
    void setCompareRaw(bool compare);
    bool isComparingRaw() const;

    // Live-stream Temporal Recursive Filter (per window)
    void setLiveRecursiveFilter(bool enabled,
                                const proc::TemporalRecursiveFilter::Options &opts);
    bool isLiveRecursiveEnabled() const noexcept { return liveRecursiveEnabled_; }
    proc::TemporalRecursiveFilter::Options liveRecursiveOptions() const;
    void resetLiveRecursiveFilter();

    // Undoable metrology operations
    void clearMeasurementsUndoable();
    void deleteMeasurementUndoable(std::uint64_t id);
    void setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts);
    void setPixelSpacingUndoable(double mmPerPx);

    void openFileDialog();
    bool saveImageAs(QString *error = nullptr);
    bool saveImageToPath(const QString &path, ImageSaveContent content,
                         QString *error = nullptr);
    QString suggestedSavePath() const;
    void applyDisplaySettings();

    std::function<void()> onTitleChanged;
    std::function<void()> onCloseRequested;
    std::function<void()> onFocusRequested;
    std::function<void()> onHistoryChanged;
    std::function<void(const QStringList &)> onOpenAdditionalFiles;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void buildUi();
    void applyInvert();
    void resetWindowLevel();
    void updateStatus();
    void updateScrollBars();
    void updateStatusPresentation();
    void setErrorStatus(const QString &detail);
    void notifyTitleChanged();
    void commitFilterResultUndoable(const proc::FilterExecutionResult &res);

    QString id_;
    QString title_;
    QString sourcePath_;
    QString statusError_;
    QString infoText_;
    QString probeText_;
    QString liveStreamMeta_;
    SourceKind sourceKind_ = SourceKind::None;
    int sampleIndex_ = -1;
    bool hasError_ = false;
    bool syncingScrollBars_ = false;

    ImageHistoryStack history_;
    std::atomic<bool> filterRunning_{false};
    std::atomic<bool> filterCancel_{false};
    std::atomic<std::uint64_t> filterJobGen_{0};
    std::thread filterWorker_;

    bool liveRecursiveEnabled_ = false;
    proc::TemporalRecursiveFilter liveRecursiveFilter_;

    ImageCanvas *canvas_ = nullptr;
    QToolBar *toolbar_ = nullptr;
    QToolButton *invert_ = nullptr;
    QToolButton *histToggle_ = nullptr;
    QToolButton *compareRawBtn_ = nullptr;
    QLabel *infoLabel_ = nullptr;
    QLabel *wlLabel_ = nullptr;
    QLabel *satLabel_ = nullptr;
    QLabel *zoomLabel_ = nullptr;
    QLabel *probeLabel_ = nullptr;
    QScrollBar *verticalScroll_ = nullptr;
    QScrollBar *horizontalScroll_ = nullptr;
    QWidget *scrollCorner_ = nullptr;
};

} // namespace ct
