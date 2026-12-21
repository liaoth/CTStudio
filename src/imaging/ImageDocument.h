#pragma once

// Widget-free ImageDocument owning original/raw buffer, committed working
// buffer, source metadata, content/saved versions, dirty state, measurements,
// pixel spacing, per-document Undo/Redo history (25-step max with deduplicated
// buffer memory accounting), reusable per-buffer statistics cache, and
// LiveFrameBundle freeze-snapshot extraction.
// Strictly Qt6::Core / Qt6::Gui / OpenCV only — NO QWidget, ADS, or SDK headers!

#include "imaging/ImageHistoryStack.h"
#include "imaging/ImageBuffer.h"
#include "io/CtImageCodec.h"
#include "processing/MetrologyFramework.h"

#include <QJsonObject>
#include <QString>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <vector>

namespace ct::imaging {

enum class DocumentSourceKind : int {
    None = 0,
    File = 1,
    Sample = 2,
    Memory = 3,
    LiveStream = 4
};

struct LiveFrameIdentity {
    std::string runId;
    int pairId = 0;
    std::uint64_t epoch = 0;
    std::uint64_t sampleSequence = 0;
    std::uint64_t streamGeneration = 0;
    std::uint64_t droppedBeforeFrame = 0;
    double positionOrAngle = 0.0;
};

struct LiveFrameBundle {
    ImageBuffer rawBuffer;
    ImageBuffer processedBuffer; // Equal to rawBuffer when no live soft-calib/avg/recursive active
    bool hasProcessed = false;
    QString filterTag;
    QString streamTitle;
    QString streamMeta;
    QString formatDescription;
    LiveFrameIdentity identity;
    std::int64_t receivedMonotonicMs = 0;

    bool valid() const noexcept { return !rawBuffer.isNull(); }
    const ImageBuffer &workingBuffer() const noexcept {
        return (!processedBuffer.isNull() && hasProcessed) ? processedBuffer : rawBuffer;
    }
};

struct CachedBufferStats {
    std::uint64_t bufferId = 0;
    bool valid = false;
    double rangeMin = 0.0;
    double rangeMax = 65535.0;
    double minVal = 0.0;
    double maxVal = 0.0;
    double meanVal = 0.0;
    double stdDev = 0.0;
    double medianVal = 0.0;
    double p05Val = 0.0;
    double p95Val = 0.0;
    double saturatedRatio = 0.0;
    std::uint64_t finiteCount = 0;
    std::uint64_t invalidCount = 0;
    std::array<std::uint32_t, 64> hist64{};
    std::vector<std::uint32_t> hist256;
};

// Pure helper computing reusable statistics for an immutable ImageBuffer (thread-safe).
CachedBufferStats computeBufferStats(const ImageBuffer &buffer, int numBins = 256);

struct FrozenSnapshotData {
    ImageBuffer rawBuffer;
    ImageBuffer workingBuffer;
    bool hasProcessed = false;
    QString activeFilterLabel;
    QString title;
    QString formatDescription;
    QString metaDescription;
    double pixelSpacingMm = 0.0;
    proc::EdgeDetectOptions edgeOptions{};
    std::vector<proc::MeasurementItem> measurements;
    std::uint64_t cnrReferenceId = 0;
    LiveFrameIdentity originLiveIdentity;
};

class ImageDocument final {
public:
    explicit ImageDocument(QString documentId = {});
    ~ImageDocument() = default;

    ImageDocument(const ImageDocument &) = delete;
    ImageDocument &operator=(const ImageDocument &) = delete;

    // Stable identity
    QString documentId() const { return documentId_; }
    void setDocumentId(QString id) { documentId_ = std::move(id); }
    std::uint64_t instanceId() const noexcept { return instanceId_; }

    // Versions & dirty state (based on working buffer identity — undoing back to saved restores clean!)
    // sourceEpoch() advances ONLY when replacing/loading/clearing the document source (never on in-place edits).
    std::uint64_t sourceEpoch() const noexcept { return sourceEpoch_; }
    std::uint64_t contentVersion() const noexcept { return contentVersion_; }
    std::uint64_t metrologyInputVersion() const noexcept { return metrologyInputVersion_; }
    std::uint64_t savedWorkingBufferId() const noexcept { return savedWorkingBufferId_; }
    bool isDirty() const noexcept;
    bool isLiveStream() const noexcept { return sourceKind_ == DocumentSourceKind::LiveStream; }
    bool hasImage() const noexcept { return !workingBuffer_.isNull(); }
    bool hasProcessedWorking() const noexcept { return hasProcessedWorking_; }

    // Source & path semantics
    DocumentSourceKind sourceKind() const noexcept { return sourceKind_; }
    QString originalSourcePath() const { return originalSourcePath_; }
    QString workingOutputPath() const { return workingOutputPath_; }
    // Effective recovery/display path: saved derived output takes precedence over original import path
    QString effectiveFilePath() const {
        return !workingOutputPath_.isEmpty() ? workingOutputPath_ : originalSourcePath_;
    }
    int sampleIndex() const noexcept { return sampleIndex_; }
    const std::optional<io::RawImportOptions> &rawImportOptions() const noexcept {
        return rawImportOptions_;
    }
    void setRawImportOptions(std::optional<io::RawImportOptions> opts) {
        rawImportOptions_ = std::move(opts);
    }
    QString title() const { return title_; }
    void setTitle(const QString &title);
    QString formatDescription() const { return formatDescription_; }
    QString activeFilterLabel() const { return activeFilterLabel_; }
    QString liveStreamMeta() const { return liveStreamMeta_; }
    QString displayTitleWithDirtyMarker() const;

    // Immutable pixel buffers
    const ImageBuffer &rawBuffer() const noexcept { return rawBuffer_; }
    const ImageBuffer &workingBuffer() const noexcept { return workingBuffer_; }
    const ImageBuffer &activeBuffer(bool compareRaw) const noexcept {
        return (compareRaw && hasProcessedWorking_ && !rawBuffer_.isNull())
                   ? rawBuffer_
                   : workingBuffer_;
    }
    QSize imageSize() const noexcept { return workingBuffer_.size(); }
    bool isSixteenBit() const noexcept {
        return workingBuffer_.format() != PixelFormat::Gray8 &&
               workingBuffer_.format() != PixelFormat::Int8 &&
               workingBuffer_.format() != PixelFormat::Invalid;
    }
    double minimumRawValue() const noexcept {
        return workingBuffer_.isNull() ? 0.0 : workingBuffer_.dynamicRangeMin();
    }
    double maximumRawValue() const noexcept {
        return workingBuffer_.isNull() ? 65535.0 : workingBuffer_.dynamicRangeMax();
    }
    int validBits() const noexcept { return workingBuffer_.validBits(); }

    // Loading & replacement (clears history, sets clean/dirty according to source kind)
    void loadFromLoadedImage(const io::LoadedCtImage &loaded,
                             DocumentSourceKind kind,
                             const QString &sourcePath,
                             const QString &title,
                             int sampleIndex = -1,
                             double fallbackPixelSpacingMm = 0.0);
    void loadFromMemoryBuffer(ImageBuffer buffer,
                              const QString &title,
                              const QString &formatDescription = {},
                              const QString &meta = {},
                              bool markDirty = true);
    void loadFromFrozenSnapshot(const FrozenSnapshotData &snapshot);
    void setErrorPlaceholder(DocumentSourceKind kind,
                             const QString &sourcePath,
                             const QString &title,
                             int sampleIndex = -1);
    void clear();

    // Live-stream presentation update (replaces current frame bundle; NEVER pushes pixel undo history!)
    void presentLiveFrameBundle(LiveFrameBundle bundle, bool skipSyncMeasurementRecompute = false);
    void setLiveStreamMeta(const QString &meta) { liveStreamMeta_ = meta; }
    const std::optional<LiveFrameBundle> &latestLiveBundle() const noexcept {
        return latestLiveBundle_;
    }
    std::optional<FrozenSnapshotData> extractFreezeSnapshot(const QString &snapshotTitle) const;

    // Undoable working pixel mutations (forbidden on LiveStream — returns false!)
    bool commitWorkingBufferUndoable(ImageBuffer newWorking,
                                     const QString &commandTitle,
                                     const QString &filterSummaryLabel,
                                     bool isProcessed = true);
    bool resetToRawUndoable();

    // Direct pixel state restore used exclusively by document undo commands
    void restoreWorkingBufferDirect(ImageBuffer working,
                                    const QString &filterLabel,
                                    bool isProcessed);

    // Lossless save bookkeeping: called ONLY after atomic write + read-back verification succeeds!
    // When expectedSourceEpoch != 0, rejects stale save callbacks whose document source was replaced.
    bool markSavedToFile(const QString &savedPath,
                         std::uint64_t savedBufferId,
                         std::uint64_t expectedSourceEpoch = 0);

    // Metrology & pixel spacing (undoable on BOTH static and live documents)
    double pixelSpacingMm() const noexcept { return pixelSpacingMm_; }
    void setPixelSpacingDirect(double mmPerPx);
    void setPixelSpacingUndoable(double mmPerPx);

    proc::EdgeDetectOptions edgeDetectOptions() const noexcept { return edgeOptions_; }
    void setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts);
    void setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts);

    const std::vector<proc::MeasurementItem> &measurements() const noexcept { return measurements_; }
    proc::MeasurementItem *findMeasurementMutable(std::uint64_t id) noexcept;
    std::uint64_t allocateMeasurementId() noexcept { return ++nextMeasurementId_; }
    std::uint64_t cnrReferenceId() const noexcept { return cnrReferenceId_; }
    void setCnrReferenceId(std::uint64_t id);

    void addMeasurementDirect(proc::MeasurementItem item);
    void replaceMeasurementDirect(const proc::MeasurementItem &item);
    void removeMeasurementDirect(std::uint64_t id);
    void setMeasurementsDirect(std::vector<proc::MeasurementItem> items, bool recompute = true);
    void applyPrecomputedMeasurements(std::vector<proc::MeasurementItem> items);

    void addMeasurementUndoable(proc::MeasurementItem item);
    void recordMeasurementModifiedUndoable(proc::MeasurementItem before, proc::MeasurementItem after);
    void deleteMeasurementUndoable(std::uint64_t id);
    void clearMeasurementsUndoable();

    // Recompute all measurements against active working buffer (can be run synchronously or via service)
    void recomputeMeasurementsSync();

    // Per-document Undo / Redo (25-step max depth)
    ImageHistoryStack &history() noexcept { return history_; }
    const ImageHistoryStack &history() const noexcept { return history_; }
    bool undo();
    bool redo();
    bool canUndo() const;
    bool canRedo() const;
    QString undoText() const;
    QString redoText() const;

    // Deduplicated pixel memory across rawBuffer_, workingBuffer_, and all history commands
    std::size_t uniqueHistoryMemoryBytes() const;

    // Reusable per-buffer statistics cache (computed once per unique bufferId)
    CachedBufferStats statsForBuffer(const ImageBuffer &buf) const;
    void injectCachedStats(CachedBufferStats stats) const;

    // Layout persistence descriptor (does NOT persist discarded transient Memory docs)
    QJsonObject sourceDescriptor() const;

    // Change hooks (invoked on owning thread only)
    std::function<void(bool pixelsChanged)> onChanged;
    std::function<void()> onHistoryChanged;
    std::function<void()> onMeasurementsChanged;
    // Optional async metrology scheduler hook: when bound (e.g. by ImageWindow),
    // ImageDocument skips synchronous pixel-scanning measurement recomputation on the
    // UI thread and delegates full subpixel/ROI/CNR computation to DisplayPreparationService.
    std::function<void()> onMetrologyRecomputeNeeded;

private:
    void notifyChanged(bool pixelsChanged);
    void scheduleOrRunMetrologyRecompute();

    QString documentId_;
    std::uint64_t instanceId_ = 0;

    DocumentSourceKind sourceKind_ = DocumentSourceKind::None;
    QString originalSourcePath_;
    QString workingOutputPath_;
    int sampleIndex_ = -1;
    std::optional<io::RawImportOptions> rawImportOptions_;
    QString title_;
    QString formatDescription_;
    QString activeFilterLabel_;
    QString liveStreamMeta_;

    ImageBuffer rawBuffer_;
    ImageBuffer workingBuffer_;
    bool hasProcessedWorking_ = false;

    std::uint64_t sourceEpoch_ = 1;
    std::uint64_t contentVersion_ = 1;
    std::uint64_t metrologyInputVersion_ = 1;
    std::uint64_t savedWorkingBufferId_ = 0;

    std::optional<LiveFrameBundle> latestLiveBundle_;

    double pixelSpacingMm_ = 0.0;
    proc::EdgeDetectOptions edgeOptions_{};
    std::vector<proc::MeasurementItem> measurements_;
    std::uint64_t nextMeasurementId_ = 0;
    std::uint64_t cnrReferenceId_ = 0;

    ImageHistoryStack history_{25};

    mutable CachedBufferStats cachedStats_;
};

} // namespace ct::imaging
