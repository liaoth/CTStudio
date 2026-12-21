#pragma once

// One independent image window. A single instance owns one widget-free
// ImageDocument (source/working buffers, history, dirty state, measurements)
// and one ImageCanvas (view state, selection, interactive draft, presentation).
// Moving or floating never reloads the image.

#include "ui/components/ImageCanvas.h"
#include "imaging/ImageHistoryStack.h"
#include "imaging/DisplayPreparationService.h"
#include "imaging/ImageBuffer.h"
#include "imaging/ImageDocument.h"
#include "imaging/ImageProcessingRuntime.h"
#include "imaging/LivePreviewPipeline.h"
#include "ui/dialogs/ImageSaveDialog.h"
#include "processing/CalibrationAlgorithms.h"
#include "processing/ImageFilterFramework.h"
#include "processing/ProcessingPresetStore.h"

#include <QHash>
#include <QJsonObject>
#include <QString>
#include <QWidget>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>
#include <vector>

class QAction;
class QLabel;
class QScrollBar;
class QResizeEvent;
class QSpinBox;
class QToolBar;
class QToolButton;

namespace ct {

class ImageWindow final : public QWidget {
public:
    enum class SourceKind { None, File, Sample, Memory, LiveStream };

    explicit ImageWindow(QString id, QWidget *parent = nullptr);
    ~ImageWindow() override;

    QString id() const { return id_; }
    imaging::ImageDocument *document() noexcept { return document_.get(); }
    const imaging::ImageDocument *document() const noexcept { return document_.get(); }
    bool hasImage() const;
    bool hasError() const { return hasError_; }
    bool isDirty() const noexcept;
    bool isLiveStream() const noexcept;

    bool openDecoded(const QString &path, const QString &title, const io::LoadedCtImage &loaded);
    bool openFile(const QString &path, const QString &title = QString(),
                  QString *error = nullptr);
    bool openRawFile(const QString &path, const io::RawImportOptions &opts,
                     const QString &title = QString(), QString *error = nullptr);
    bool openSample(int index, QString *error = nullptr);
    void openInMemoryImage(const QImage &image, const QString &title,
                           const QString &meta = QString(), bool markDirty = true);
    void openInMemoryBuffer(imaging::ImageBuffer buffer, const QString &title,
                            const QString &formatDescription = QString(),
                            const QString &meta = QString(), bool markDirty = true);
    void openFrozenSnapshot(const imaging::FrozenSnapshotData &snapshot,
                            const ImageCanvas::ViewState &viewState);
    // Off-UI asynchronous live stream submission (zero-copy external owner!)
    void submitLiveStreamPacket(imaging::LivePreviewInput input);
    imaging::LivePipelineStats livePipelineStats() const;

    // Legacy synchronous live stream adapter (compatibility for direct unit tests)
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
    QString rawTitle() const;
    void setDisplayTitle(const QString &title);
    QString sourcePath() const;
    QString originalSourcePath() const;
    QString workingOutputPath() const;
    SourceKind sourceKind() const;
    int sampleIndex() const;
    QString statusText() const;
    bool isFullStatusVisible() const noexcept { return fullStatusVisible_; }
    void setFullStatusVisible(bool full, bool persistSetting = true);
    void setEmbeddedPreviewMode(bool embedded);
    ImageCanvas *canvas() const { return canvas_; }

    // Per-window Undo / Redo API (strictly isolated per ImageDocument!)
    bool undo();
    bool redo();
    bool canUndo() const;
    bool canRedo() const;
    QString undoText() const;
    QString redoText() const;
    ImageHistoryStack &history();

    // Undoable image processing & metrology operations
    bool isFilterRunning() const;
    std::uint64_t documentInstanceId() const noexcept;
    std::uint64_t contentVersion() const noexcept;
    void cancelRunningFilter();
    void finishAllScopedTasks();
    bool requestFilterPreview(
        const QString &algorithmId, const proc::FilterParameterMap &params,
        bool applyOnRaw,
        std::function<void(const proc::FilterExecutionResult &)> onFinished = {});
    void clearFilterPreview();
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
    bool applyCustomTaskAsync(
        std::function<proc::FilterExecutionResult(const cv::Mat &, const proc::FilterExecutionContext &)> task,
        bool applyOnRaw,
        std::function<void(int)> onProgress = {},
        std::function<void(const proc::FilterExecutionResult &)> onFinished = {},
        const QString &taskTitle = {});
    bool applyRecipeAsync(
        const proc::ProcessingRecipePreset &recipe,
        bool applyOnRaw,
        std::function<void(int)> onProgress = {},
        std::function<void(const proc::RecipeExecutionResult &)> onFinished = {});
    void commitExternalResultUndoable(const QImage &outputImage,
                                      const QString &commandTitle,
                                      const QString &summaryLabel);
    void commitExternalBufferUndoable(imaging::ImageBuffer outputBuffer,
                                      const QString &commandTitle,
                                      const QString &summaryLabel);
    bool applyFilterSyncForTest(const QString &algorithmId,
                                const proc::FilterParameterMap &params,
                                bool applyOnRaw = true,
                                proc::FilterExecutionResult *outResult = nullptr);

    void resetToRawUndoable();
    void toggleCompareRaw();
    void setCompareRaw(bool compare);
    bool isComparingRaw() const;

    // Live-stream software calibration, sliding frame average & recursive filter (preview-only)
    void setLiveCalibrationOptions(const proc::LiveCalibrationOptions &opts);
    proc::LiveCalibrationOptions liveCalibrationOptions() const noexcept { return liveCalibOpts_; }
    void setLiveSlidingAverage(bool enabled, int windowSize);
    bool isLiveSlidingAverageEnabled() const noexcept { return liveSlidingAvgEnabled_; }
    int liveSlidingAverageWindow() const noexcept { return liveSlidingAvgFilter_.windowSize(); }
    void resetLiveSlidingAverage();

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
    // Lossless working-pixel persistence (atomic write + read-back verification -> clears dirty!)
    static bool isLosslessWorkingFormat(const QString &path);
    QString suggestedLosslessSavePath() const;
    bool saveWorkingLosslessSync(const QString &path, QString *error = nullptr);
    void saveWorkingLosslessAsync(const QString &path,
                                  std::function<void(bool ok, const QString &error)> done);
    void saveWorkingInteractiveAsync(
        std::function<void(bool saved, bool canceled, const QString &error)> done);
    void saveWorkingAsInteractiveAsync(
        std::function<void(bool saved, bool canceled, const QString &error)> done);
    QString suggestedSavePath() const;
    void applyDisplaySettings();

    std::function<void()> onTitleChanged;
    std::function<void()> onCloseRequested;
    std::function<void()> onFocusRequested;
    std::function<void()> onHistoryChanged;
    std::function<void()> onViewChanged;
    std::function<void(const QStringList &)> onOpenAdditionalFiles;
    std::function<void()> onWindowLevelPanelRequested;
    std::function<std::optional<std::pair<double, double>>(ImageWindow *)> onSequenceRangeRequested;
    std::function<void(ImageCanvas::ToolMode)> onToolModeRequested;
    std::function<quint64(const QString &, int, std::function<void()>)> onTaskBegin;
    std::function<void(quint64, int, const QString &)> onTaskUpdate;
    std::function<void(quint64)> onTaskFinish;
    // Invoked when an offline pixel-modifying operation is triggered on a LiveStream
    // window: freezes latest presented LiveFrameBundle into a new static document tab.
    std::function<ImageWindow *(ImageWindow *)> onFreezeLiveSnapshotRequested;

protected:
    void resizeEvent(QResizeEvent *event) override;

private:
    void buildUi();
    void applyInvert();
    void resetWindowLevel();
    void updateStatus();
    void updateScrollBars();
    void updateStatusPresentation();
    void syncToolbarToolButtons();
    void syncCrosshairControls();
    void populateCrosshairMenu(QToolButton *button);
    void setErrorStatus(const QString &detail);
    void notifyTitleChanged();
    ImageWindow *resolveOfflineMutationTarget();
    void commitFilterResultUndoable(const proc::FilterExecutionResult &res, int validBits);
    void ensureLivePipeline();
    void syncLivePipelineConfig(bool resetStatefulFilters = false);
    void notifyLiveDisplayMappingChanged(bool userChangedWindow = true);
    void stopLivePipelineAsync();
    void handleLivePresentedPacket(std::uint64_t sessionToken, imaging::LivePresentedPacket pkt);
    void scheduleAsyncDisplayMapping(const ImageCanvas::ViewState &vs, bool computeStats = false);
    void scheduleAsyncMetrologyRecompute();

    struct ScopedTaskHandle {
        quint64 id = 0;
        std::function<void(int, const QString &)> update;
        std::function<void()> finishOnce;
    };
    struct ActiveProgressTask {
        quint64 taskId = 0;
        std::function<void()> finishOnce;
    };
    ScopedTaskHandle registerScopedTask(const QString &title, int initialPercent,
                                        std::function<void()> onCancel);

    QString id_;
    std::vector<ActiveProgressTask> activeProgressTasks_;
    std::unique_ptr<imaging::ImageDocument> document_;
    std::shared_ptr<imaging::LivePreviewPipeline> livePipeline_;
    QString statusError_;
    QString infoText_;
    QString probeText_;
    bool hasError_ = false;
    bool syncingScrollBars_ = false;
    std::uint64_t activeJobId_ = 0;
    std::uint64_t filterPreviewGeneration_ = 0;
    imaging::JobHandle filterPreviewJob_;
    std::uint64_t displayMapGen_ = 0;
    std::uint64_t metrologyGen_ = 0;
    // Strictly monotonic live-session token (NEVER reset to 0!) preventing late queued
    // live callbacks from ever overwriting static/rebuilt documents (R2).
    std::uint64_t liveSessionToken_ = 0;
    std::uint64_t lastPresentedLiveGen_ = 0;
    std::uint64_t lastPresentedLiveConfigVer_ = 0;
    std::uint64_t lastPresentedLiveSeq_ = 0;
    std::uint64_t requiredLiveConfigVer_ = 0;
    std::uint64_t requiredLiveMappingVer_ = 0;
    std::uint64_t requiredLiveMetrologyVer_ = 0;
    std::uint64_t lastSyncedCalibVersion_ = 0;
    imaging::DisplayMappingParams lastNotifiedLiveMapping_{};
    bool lastNotifiedLiveCompareRaw_ = false;
    bool hasNotifiedLiveMapping_ = false;
    bool liveAutoWindowInitialized_ = false;

    proc::LiveCalibrationOptions liveCalibOpts_{};
    bool liveSlidingAvgEnabled_ = false;
    proc::LiveSlidingAverageFilter liveSlidingAvgFilter_{4};
    bool liveRecursiveEnabled_ = false;
    proc::TemporalRecursiveFilter liveRecursiveFilter_;

    ImageCanvas *canvas_ = nullptr;
    QToolBar *toolbar_ = nullptr;
    QToolButton *rangePresetBtn_ = nullptr;
    QToolButton *calUnitBtn_ = nullptr;
    QToolButton *invert_ = nullptr;
    QToolButton *histToggle_ = nullptr;
    QToolButton *compareRawBtn_ = nullptr;
    QToolButton *crosshairBtn_ = nullptr;
    QToolButton *statusDetailBtn_ = nullptr;
    QAction *openAction_ = nullptr;
    QAction *focusAction_ = nullptr;
    bool fullStatusVisible_ = false;
    bool embeddedPreviewMode_ = false;
    QHash<int, QAction *> toolbarToolActions_;
    QWidget *crosshairBar_ = nullptr;
    QSpinBox *crosshairXSpin_ = nullptr;
    QSpinBox *crosshairYSpin_ = nullptr;
    QLabel *infoLabel_ = nullptr;
    QLabel *wlLabel_ = nullptr;
    QLabel *satLabel_ = nullptr;
    QLabel *zoomLabel_ = nullptr;
    class ProbeLabel;
    ProbeLabel *probeLabel_ = nullptr;
    QScrollBar *verticalScroll_ = nullptr;
    QScrollBar *horizontalScroll_ = nullptr;
    QWidget *scrollCorner_ = nullptr;
};

} // namespace ct
