#include "imaging/ImageDocument.h"

#include "imaging/ImageProcessingRuntime.h"

#include <QFileInfo>

#include <opencv2/core.hpp>

#include <algorithm>
#include <cmath>
#include <limits>
#include <unordered_set>

namespace ct::imaging {

namespace {

// ============================================================================
// Document-Owned Undo Commands (ZERO QWidget / ImageCanvas dependency!)
// ============================================================================

class WorkingBufferCommand final : public IImageUndoCommand {
public:
    WorkingBufferCommand(ImageDocument *doc,
                         QString title,
                         ImageBuffer beforeBuf, QString beforeLabel, bool beforeProcessed,
                         ImageBuffer afterBuf, QString afterLabel, bool afterProcessed)
        : doc_(doc), title_(std::move(title)),
          beforeBuf_(std::move(beforeBuf)), beforeLabel_(std::move(beforeLabel)),
          beforeProcessed_(beforeProcessed),
          afterBuf_(std::move(afterBuf)), afterLabel_(std::move(afterLabel)),
          afterProcessed_(afterProcessed) {}

    QString label() const override { return title_; }
    bool modifiesPixels() const noexcept override { return true; }
    void undo() override {
        if (doc_) doc_->restoreWorkingBufferDirect(beforeBuf_, beforeLabel_, beforeProcessed_);
    }
    void redo() override {
        if (doc_) doc_->restoreWorkingBufferDirect(afterBuf_, afterLabel_, afterProcessed_);
    }
    void visitBufferFootprints(
        const std::function<void(std::uint64_t, std::size_t)> &visitor) const override {
        if (!visitor) return;
        if (!beforeBuf_.isNull()) visitor(beforeBuf_.bufferId(), beforeBuf_.byteCount());
        if (!afterBuf_.isNull()) visitor(afterBuf_.bufferId(), afterBuf_.byteCount());
    }

private:
    ImageDocument *doc_ = nullptr;
    QString title_;
    ImageBuffer beforeBuf_;
    QString beforeLabel_;
    bool beforeProcessed_ = false;
    ImageBuffer afterBuf_;
    QString afterLabel_;
    bool afterProcessed_ = false;
};

class AddMeasurementDocCommand final : public IImageUndoCommand {
public:
    AddMeasurementDocCommand(ImageDocument *doc, proc::MeasurementItem item)
        : doc_(doc), item_(std::move(item)) {}
    QString label() const override {
        return QStringLiteral("添加%1测量").arg(proc::measurementKindName(item_.kind));
    }
    void undo() override { if (doc_) doc_->removeMeasurementDirect(item_.id); }
    void redo() override { if (doc_) doc_->addMeasurementDirect(item_); }

private:
    ImageDocument *doc_ = nullptr;
    proc::MeasurementItem item_;
};

class ModifyMeasurementDocCommand final : public IImageUndoCommand {
public:
    ModifyMeasurementDocCommand(ImageDocument *doc,
                                proc::MeasurementItem before,
                                proc::MeasurementItem after)
        : doc_(doc), before_(std::move(before)), after_(std::move(after)) {}
    QString label() const override {
        return QStringLiteral("调整%1测量").arg(proc::measurementKindName(after_.kind));
    }
    void undo() override { if (doc_) doc_->replaceMeasurementDirect(before_); }
    void redo() override { if (doc_) doc_->replaceMeasurementDirect(after_); }

private:
    ImageDocument *doc_ = nullptr;
    proc::MeasurementItem before_;
    proc::MeasurementItem after_;
};

class RemoveMeasurementDocCommand final : public IImageUndoCommand {
public:
    RemoveMeasurementDocCommand(ImageDocument *doc, proc::MeasurementItem item)
        : doc_(doc), item_(std::move(item)) {}
    QString label() const override {
        return QStringLiteral("删除%1测量").arg(proc::measurementKindName(item_.kind));
    }
    void undo() override { if (doc_) doc_->addMeasurementDirect(item_); }
    void redo() override { if (doc_) doc_->removeMeasurementDirect(item_.id); }

private:
    ImageDocument *doc_ = nullptr;
    proc::MeasurementItem item_;
};

class ClearMeasurementsDocCommand final : public IImageUndoCommand {
public:
    ClearMeasurementsDocCommand(ImageDocument *doc, std::vector<proc::MeasurementItem> prev)
        : doc_(doc), prev_(std::move(prev)) {}
    QString label() const override { return QStringLiteral("清空全部测量"); }
    void undo() override { if (doc_) doc_->setMeasurementsDirect(prev_); }
    void redo() override { if (doc_) doc_->setMeasurementsDirect({}); }

private:
    ImageDocument *doc_ = nullptr;
    std::vector<proc::MeasurementItem> prev_;
};

class EdgeOptionsDocCommand final : public IImageUndoCommand {
public:
    EdgeOptionsDocCommand(ImageDocument *doc,
                          proc::EdgeDetectOptions before,
                          proc::EdgeDetectOptions after)
        : doc_(doc), before_(before), after_(after) {}
    QString label() const override { return QStringLiteral("修改自动寻边参数"); }
    void undo() override { if (doc_) doc_->setEdgeDetectOptionsDirect(before_); }
    void redo() override { if (doc_) doc_->setEdgeDetectOptionsDirect(after_); }

private:
    ImageDocument *doc_ = nullptr;
    proc::EdgeDetectOptions before_;
    proc::EdgeDetectOptions after_;
};

class PixelSpacingDocCommand final : public IImageUndoCommand {
public:
    PixelSpacingDocCommand(ImageDocument *doc, double before, double after)
        : doc_(doc), before_(before), after_(after) {}
    QString label() const override { return QStringLiteral("修改像素物理标定"); }
    void undo() override { if (doc_) doc_->setPixelSpacingDirect(before_); }
    void redo() override { if (doc_) doc_->setPixelSpacingDirect(after_); }

private:
    ImageDocument *doc_ = nullptr;
    double before_ = 0.0;
    double after_ = 0.0;
};

} // namespace

// ============================================================================
// Reusable Buffer Statistics (parallel local-accumulate + reduce via cv::parallel_for_)
// ============================================================================

CachedBufferStats computeBufferStats(const ImageBuffer &buffer, int numBins) {
    CachedBufferStats st;
    if (buffer.isNull()) return st;
    const int bins = std::clamp(numBins, 32, 1024);
    st.bufferId = buffer.bufferId();
    st.hist256.assign(static_cast<std::size_t>(bins), 0U);
    st.hist64.fill(0U);

    const int w = buffer.width();
    const int h = buffer.height();
    const PixelFormat fmt = buffer.format();
    const bool simpleUnsigned = (fmt == PixelFormat::Gray8 || fmt == PixelFormat::Gray16);
    const double typeMax = buffer.dynamicRangeMax();
    const double satThresh = (fmt == PixelFormat::Float32)
                                 ? std::numeric_limits<double>::infinity()
                                 : (fmt == PixelFormat::Gray8
                                        ? 254.0
                                        : (typeMax > 0.0 ? typeMax * 0.995 : typeMax));

    auto readRowVal = [](const std::uint8_t *row, PixelFormat f, int x) noexcept -> double {
        switch (f) {
        case PixelFormat::Gray8:   return static_cast<double>(row[x]);
        case PixelFormat::Int8:    return static_cast<double>(reinterpret_cast<const std::int8_t *>(row)[x]);
        case PixelFormat::Gray16:  return static_cast<double>(reinterpret_cast<const std::uint16_t *>(row)[x]);
        case PixelFormat::Int16:   return static_cast<double>(reinterpret_cast<const std::int16_t *>(row)[x]);
        case PixelFormat::Int24:
        case PixelFormat::Int32:   return static_cast<double>(reinterpret_cast<const std::int32_t *>(row)[x]);
        case PixelFormat::UInt24:
        case PixelFormat::UInt32:  return static_cast<double>(reinterpret_cast<const std::uint32_t *>(row)[x]);
        case PixelFormat::Float32: return static_cast<double>(reinterpret_cast<const float *>(row)[x]);
        case PixelFormat::Invalid:
        default: return 0.0;
        }
    };

    const int numStripes = std::max(1, std::min(h, cv::getNumThreads() * 2));
    struct LocalAccum {
        double minV = std::numeric_limits<double>::infinity();
        double maxV = -std::numeric_limits<double>::infinity();
        double mean = 0.0;
        double m2 = 0.0;
        std::uint64_t sat = 0;
        std::uint64_t count = 0;
        std::uint64_t invalid = 0;
    };
    std::vector<LocalAccum> locals(static_cast<std::size_t>(numStripes));
    const int rowsPerStripe = (h + numStripes - 1) / numStripes;

    // Pass 1: exact parallel double-precision min/max/Welford mean & M2/saturation/invalid count
    cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
        for (int s = range.start; s < range.end; ++s) {
            const int y0 = s * rowsPerStripe;
            const int y1 = std::min(h, y0 + rowsPerStripe);
            if (y0 >= y1) continue;
            auto &acc = locals[static_cast<std::size_t>(s)];
            for (int y = y0; y < y1; ++y) {
                const std::uint8_t *row = buffer.constRowPtr(y);
                for (int x = 0; x < w; ++x) {
                    const double v = readRowVal(row, fmt, x);
                    if (!std::isfinite(v)) {
                        ++acc.invalid;
                        continue;
                    }
                    if (v < acc.minV) acc.minV = v;
                    if (v > acc.maxV) acc.maxV = v;
                    ++acc.count;
                    const double delta = v - acc.mean;
                    acc.mean += delta / static_cast<double>(acc.count);
                    acc.m2 += delta * (v - acc.mean);
                    if (v >= satThresh) ++acc.sat;
                }
            }
        }
    });

    // Chan's parallel merge of Welford accumulators
    double gMin = std::numeric_limits<double>::infinity();
    double gMax = -std::numeric_limits<double>::infinity();
    double gMean = 0.0;
    double gM2 = 0.0;
    std::uint64_t gSat = 0;
    std::uint64_t gCount = 0;
    std::uint64_t gInvalid = 0;
    for (int s = 0; s < numStripes; ++s) {
        const auto &acc = locals[static_cast<std::size_t>(s)];
        gInvalid += acc.invalid;
        if (acc.count == 0) continue;
        if (acc.minV < gMin) gMin = acc.minV;
        if (acc.maxV > gMax) gMax = acc.maxV;
        gSat += acc.sat;
        if (gCount == 0) {
            gMean = acc.mean;
            gM2 = acc.m2;
            gCount = acc.count;
        } else {
            const double delta = acc.mean - gMean;
            const std::uint64_t combined = gCount + acc.count;
            gMean += delta * (static_cast<double>(acc.count) / static_cast<double>(combined));
            gM2 += acc.m2 + delta * delta * (static_cast<double>(gCount) * static_cast<double>(acc.count) /
                                             static_cast<double>(combined));
            gCount = combined;
        }
    }
    st.finiteCount = gCount;
    st.invalidCount = gInvalid;
    if (gCount == 0) return st;

    // Histogram range: preserve [0, 255]/[0, 65535] for Gray8/Gray16, use finite [gMin, gMax] for signed/wide/float
    double histLo = simpleUnsigned ? 0.0 : gMin;
    double histHi = simpleUnsigned ? (fmt == PixelFormat::Gray8 ? 255.0 : 65535.0) : gMax;
    if (!simpleUnsigned && !(histHi > histLo)) {
        histLo = gMin - 0.5;
        histHi = gMax + 0.5;
    }
    st.rangeMin = histLo;
    st.rangeMax = histHi;
    const double rawSpan = histHi - histLo;
    const bool useHalf = !std::isfinite(rawSpan);
    const double halfLo = histLo * 0.5;
    const double span = useHalf ? std::max(1e-12, histHi * 0.5 - halfLo) : std::max(1e-12, rawSpan);
    const double invSpan = 1.0 / span;

    // Pass 2: parallel histogram binning over [histLo, histHi]
    auto histScratch = ScratchBufferPool::instance().acquire(numStripes, bins, CV_32SC1);
    cv::Mat &histMat = histScratch.mat();
    histMat.setTo(0);
    cv::parallel_for_(cv::Range(0, numStripes), [&](const cv::Range &range) {
        for (int s = range.start; s < range.end; ++s) {
            const int y0 = s * rowsPerStripe;
            const int y1 = std::min(h, y0 + rowsPerStripe);
            if (y0 >= y1) continue;
            auto *stripeHist = reinterpret_cast<std::uint32_t *>(histMat.ptr<std::int32_t>(s));
            for (int y = y0; y < y1; ++y) {
                const std::uint8_t *row = buffer.constRowPtr(y);
                for (int x = 0; x < w; ++x) {
                    const double v = readRowVal(row, fmt, x);
                    if (!std::isfinite(v)) continue;
                    const double norm = useHalf ? ((v * 0.5 - halfLo) * invSpan) : ((v - histLo) * invSpan);
                    const int b = std::clamp(static_cast<int>(norm * (bins - 1)), 0, bins - 1);
                    ++stripeHist[static_cast<std::size_t>(b)];
                }
            }
        }
    });

    for (int s = 0; s < numStripes; ++s) {
        const auto *stripeHist = reinterpret_cast<const std::uint32_t *>(histMat.ptr<std::int32_t>(s));
        for (int b = 0; b < bins; ++b) {
            st.hist256[static_cast<std::size_t>(b)] += stripeHist[static_cast<std::size_t>(b)];
        }
    }

    st.valid = true;
    st.minVal = gMin;
    st.maxVal = gMax;
    st.meanVal = gMean;
    st.stdDev = std::sqrt(std::max(0.0, gM2 / static_cast<double>(gCount)));
    st.saturatedRatio = static_cast<double>(gSat) / static_cast<double>(gCount);

    for (int b = 0; b < bins; ++b) {
        const int b64 = std::clamp((b * 64) / bins, 0, 63);
        st.hist64[static_cast<std::size_t>(b64)] += st.hist256[static_cast<std::size_t>(b)];
    }

    auto quantileAt = [&](double q) -> double {
        const double target = std::clamp(q, 0.0, 1.0) * static_cast<double>(gCount);
        double cum = 0.0;
        for (int b = 0; b < bins; ++b) {
            cum += static_cast<double>(st.hist256[static_cast<std::size_t>(b)]);
            if (cum >= target) {
                const double frac = static_cast<double>(b) / std::max(1, bins - 1);
                return useHalf ? ((halfLo + frac * span) * 2.0) : (histLo + frac * span);
            }
        }
        return histHi;
    };
    st.p05Val = quantileAt(0.05);
    st.medianVal = quantileAt(0.50);
    st.p95Val = quantileAt(0.95);
    return st;
}

// ============================================================================
// ImageDocument
// ============================================================================

ImageDocument::ImageDocument(QString documentId)
    : documentId_(std::move(documentId)),
      instanceId_(ImageProcessingRuntime::allocateDocumentInstanceId()) {
    history_.onChanged = [this]() {
        if (onHistoryChanged) onHistoryChanged();
    };
}

bool ImageDocument::isDirty() const noexcept {
    if (!hasImage() || sourceKind_ == DocumentSourceKind::LiveStream) return false;
    return savedWorkingBufferId_ == 0 || workingBuffer_.bufferId() != savedWorkingBufferId_;
}

void ImageDocument::setTitle(const QString &title) {
    if (title_ == title) return;
    title_ = title;
    notifyChanged(false);
}

QString ImageDocument::displayTitleWithDirtyMarker() const {
    QString base = title_.isEmpty() ? QStringLiteral("未命名图像") : title_;
    if (isDirty()) {
        base += QStringLiteral(" *");
    }
    return base;
}

void ImageDocument::loadFromLoadedImage(const io::LoadedCtImage &loaded,
                                        DocumentSourceKind kind,
                                        const QString &sourcePath,
                                        const QString &title,
                                        int sampleIndex,
                                        double fallbackPixelSpacingMm) {
    history_.clear();
    latestLiveBundle_.reset();
    cachedStats_ = {};

    ImageBuffer buf;
    if (loaded.native) {
        buf = ImageBuffer::fromNativePlane(loaded.native, IntensitySemantics::RawDetectorCounts);
    }
    if (buf.isNull()) {
        buf = ImageBuffer::fromQImage(loaded.image, std::min(16, loaded.validBits),
                                      IntensitySemantics::RawDetectorCounts);
        if (!buf.isNull() && !buf.native) {
            buf = buf.withNativeMetadata(nullptr);
        }
    }
    rawBuffer_ = buf;
    workingBuffer_ = buf;
    hasProcessedWorking_ = false;
    activeFilterLabel_.clear();
    sourceKind_ = kind;
    originalSourcePath_ = (kind == DocumentSourceKind::File || kind == DocumentSourceKind::Sample)
                              ? QFileInfo(sourcePath).absoluteFilePath()
                              : QString();
    workingOutputPath_.clear();
    sampleIndex_ = (kind == DocumentSourceKind::Sample) ? sampleIndex : -1;
    rawImportOptions_.reset();
    title_ = !title.isEmpty() ? title
                              : (!sourcePath.isEmpty() ? QFileInfo(sourcePath).completeBaseName()
                                                       : QStringLiteral("未命名图像"));
    if (!loaded.formatDescription.isEmpty()) {
        formatDescription_ = loaded.formatDescription;
    } else {
        formatDescription_ = (buf.format() == PixelFormat::Gray16)
                                 ? QStringLiteral("Mono16")
                                 : QStringLiteral("Mono8");
    }
    liveStreamMeta_.clear();
    pixelSpacingMm_ = (loaded.pixelSpacingMm > 1e-9)
                          ? loaded.pixelSpacingMm
                          : std::max(0.0, fallbackPixelSpacingMm);
    measurements_.clear();
    cnrReferenceId_ = 0;

    savedWorkingBufferId_ = (kind == DocumentSourceKind::File || kind == DocumentSourceKind::Sample)
                                ? workingBuffer_.bufferId()
                                : 0;
    ++sourceEpoch_;
    ++contentVersion_;
    ++metrologyInputVersion_;
    notifyChanged(true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::setErrorPlaceholder(DocumentSourceKind kind,
                                        const QString &sourcePath,
                                        const QString &title,
                                        int sampleIndex) {
    clear();
    sourceKind_ = kind;
    originalSourcePath_ = sourcePath;
    title_ = title;
    sampleIndex_ = sampleIndex;
    notifyChanged(false);
}

void ImageDocument::loadFromMemoryBuffer(ImageBuffer buffer,
                                         const QString &title,
                                         const QString &formatDescription,
                                         const QString &meta,
                                         bool markDirty) {
    history_.clear();
    latestLiveBundle_.reset();
    cachedStats_ = {};

    if (!buffer.isNull() && !buffer.native) {
        buffer = buffer.withNativeMetadata(nullptr);
    }
    rawBuffer_ = buffer;
    workingBuffer_ = std::move(buffer);
    hasProcessedWorking_ = false;
    activeFilterLabel_.clear();
    sourceKind_ = DocumentSourceKind::Memory;
    originalSourcePath_.clear();
    workingOutputPath_.clear();
    sampleIndex_ = -1;
    rawImportOptions_.reset();
    title_ = title.isEmpty() ? QStringLiteral("处理结果") : title;
    formatDescription_ = !formatDescription.isEmpty()
                             ? formatDescription
                             : (isSixteenBit() ? QStringLiteral("Mono16") : QStringLiteral("Mono8"));
    liveStreamMeta_ = meta;
    measurements_.clear();
    cnrReferenceId_ = 0;
    savedWorkingBufferId_ = markDirty ? 0 : workingBuffer_.bufferId();
    ++sourceEpoch_;
    ++contentVersion_;
    ++metrologyInputVersion_;
    notifyChanged(true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::loadFromFrozenSnapshot(const FrozenSnapshotData &snapshot) {
    history_.clear();
    latestLiveBundle_.reset();
    cachedStats_ = {};

    rawBuffer_ = snapshot.rawBuffer;
    workingBuffer_ = snapshot.workingBuffer.isNull() ? snapshot.rawBuffer : snapshot.workingBuffer;
    hasProcessedWorking_ = snapshot.hasProcessed && !snapshot.workingBuffer.isNull() &&
                           snapshot.workingBuffer.bufferId() != snapshot.rawBuffer.bufferId();
    activeFilterLabel_ = snapshot.activeFilterLabel;
    sourceKind_ = DocumentSourceKind::Memory;
    originalSourcePath_.clear();
    workingOutputPath_.clear();
    sampleIndex_ = -1;
    rawImportOptions_.reset();
    title_ = snapshot.title.isEmpty() ? QStringLiteral("实时快照") : snapshot.title;
    formatDescription_ = snapshot.formatDescription.isEmpty()
                             ? (isSixteenBit() ? QStringLiteral("Mono16 Snapshot") : QStringLiteral("Mono8 Snapshot"))
                             : snapshot.formatDescription;
    liveStreamMeta_ = snapshot.metaDescription;
    pixelSpacingMm_ = snapshot.pixelSpacingMm;
    edgeOptions_ = snapshot.edgeOptions;
    measurements_ = snapshot.measurements;
    cnrReferenceId_ = snapshot.cnrReferenceId;
    for (const auto &m : measurements_) {
        nextMeasurementId_ = std::max(nextMeasurementId_, m.id);
    }
    // Frozen snapshots are brand-new unsaved static documents (empty history, dirty = true)
    savedWorkingBufferId_ = 0;
    ++sourceEpoch_;
    ++contentVersion_;
    ++metrologyInputVersion_;
    notifyChanged(true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::clear() {
    history_.clear();
    latestLiveBundle_.reset();
    cachedStats_ = {};
    rawBuffer_ = {};
    workingBuffer_ = {};
    hasProcessedWorking_ = false;
    activeFilterLabel_.clear();
    sourceKind_ = DocumentSourceKind::None;
    originalSourcePath_.clear();
    workingOutputPath_.clear();
    sampleIndex_ = -1;
    rawImportOptions_.reset();
    formatDescription_.clear();
    liveStreamMeta_.clear();
    measurements_.clear();
    cnrReferenceId_ = 0;
    savedWorkingBufferId_ = 0;
    ++sourceEpoch_;
    ++contentVersion_;
    ++metrologyInputVersion_;
    notifyChanged(true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::presentLiveFrameBundle(LiveFrameBundle bundle,
                                           bool skipSyncMeasurementRecompute) {
    if (!bundle.valid()) return;
    const bool transitioningToLive = (sourceKind_ != DocumentSourceKind::LiveStream);
    if (transitioningToLive) {
        // Switching into LiveStream clears any prior static pixel history and advances sourceEpoch
        history_.clear();
        ++sourceEpoch_;
    }
    sourceKind_ = DocumentSourceKind::LiveStream;
    originalSourcePath_.clear();
    workingOutputPath_.clear();
    sampleIndex_ = -1;
    rawImportOptions_.reset();
    if (!bundle.streamTitle.isEmpty()) title_ = bundle.streamTitle;
    liveStreamMeta_ = bundle.streamMeta;
    formatDescription_ = bundle.formatDescription.isEmpty()
                             ? QStringLiteral("Mono%1 Live").arg(bundle.rawBuffer.validBits())
                             : bundle.formatDescription;

    rawBuffer_ = bundle.rawBuffer;
    workingBuffer_ = bundle.workingBuffer();
    hasProcessedWorking_ = bundle.hasProcessed &&
                           workingBuffer_.bufferId() != rawBuffer_.bufferId();
    activeFilterLabel_ = bundle.filterTag;
    savedWorkingBufferId_ = workingBuffer_.bufferId(); // Live preview is never marked dirty
    latestLiveBundle_ = std::move(bundle);
    ++contentVersion_;
    ++metrologyInputVersion_;
    if (!skipSyncMeasurementRecompute && !measurements_.empty()) {
        if (onMetrologyRecomputeNeeded) {
            onMetrologyRecomputeNeeded();
        } else {
            recomputeMeasurementsSync();
        }
    }
    notifyChanged(true);
}

std::optional<FrozenSnapshotData> ImageDocument::extractFreezeSnapshot(
    const QString &snapshotTitle) const {
    if (!hasImage()) return std::nullopt;
    FrozenSnapshotData snap;
    if (latestLiveBundle_.has_value() && latestLiveBundle_->valid()) {
        // Capture strictly from the exact same latest presented LiveFrameBundle!
        const auto &b = *latestLiveBundle_;
        snap.rawBuffer = b.rawBuffer;
        snap.workingBuffer = b.workingBuffer();
        snap.hasProcessed = b.hasProcessed &&
                            snap.workingBuffer.bufferId() != snap.rawBuffer.bufferId();
        snap.activeFilterLabel = b.filterTag;
        snap.formatDescription = b.formatDescription;
        snap.metaDescription = b.streamMeta;
        snap.originLiveIdentity = b.identity;
    } else {
        snap.rawBuffer = rawBuffer_;
        snap.workingBuffer = workingBuffer_;
        snap.hasProcessed = hasProcessedWorking_;
        snap.activeFilterLabel = activeFilterLabel_;
        snap.formatDescription = formatDescription_;
        snap.metaDescription = liveStreamMeta_;
    }
    snap.title = snapshotTitle.isEmpty() ? (title_ + QStringLiteral(" · 快照")) : snapshotTitle;
    snap.pixelSpacingMm = pixelSpacingMm_;
    snap.edgeOptions = edgeOptions_;
    snap.measurements = measurements_;
    snap.cnrReferenceId = cnrReferenceId_;
    return snap;
}

bool ImageDocument::commitWorkingBufferUndoable(ImageBuffer newWorking,
                                                const QString &commandTitle,
                                                const QString &filterSummaryLabel,
                                                bool isProcessed) {
    if (newWorking.isNull() || !hasImage()) return false;
    // LiveStream documents NEVER accumulate pixel undo history (must freeze to snapshot first!)
    if (sourceKind_ == DocumentSourceKind::LiveStream) return false;
    if (!newWorking.native) {
        newWorking = newWorking.withNativeMetadata(rawBuffer_.native.get());
    }

    history_.pushAndExecute(std::make_unique<WorkingBufferCommand>(
        this, commandTitle,
        workingBuffer_, activeFilterLabel_, hasProcessedWorking_,
        std::move(newWorking), filterSummaryLabel, isProcessed));
    return true;
}

bool ImageDocument::resetToRawUndoable() {
    if (!hasImage() || !hasProcessedWorking_ || sourceKind_ == DocumentSourceKind::LiveStream) {
        return false;
    }
    history_.pushAndExecute(std::make_unique<WorkingBufferCommand>(
        this, QStringLiteral("还原原图"),
        workingBuffer_, activeFilterLabel_, true,
        rawBuffer_, QString(), false));
    return true;
}

void ImageDocument::scheduleOrRunMetrologyRecompute() {
    if (measurements_.empty() || workingBuffer_.isNull()) return;
    if (onMetrologyRecomputeNeeded) {
        onMetrologyRecomputeNeeded();
    } else {
        recomputeMeasurementsSync();
    }
}

void ImageDocument::restoreWorkingBufferDirect(ImageBuffer working,
                                               const QString &filterLabel,
                                               bool isProcessed) {
    if (working.isNull()) return;
    if (rawBuffer_.isNull()) rawBuffer_ = working;
    workingBuffer_ = std::move(working);
    activeFilterLabel_ = isProcessed ? filterLabel : QString();
    hasProcessedWorking_ = isProcessed;
    ++contentVersion_;
    ++metrologyInputVersion_;
    if (!measurements_.empty()) {
        if (onMetrologyRecomputeNeeded) {
            // Invalidate pixel-derived ROI stats & schedule off-UI analysis; keep lightweight geometry!
            for (auto &m : measurements_) {
                m.roiStats.valid = false;
                m.roiStats.cnr = 0.0;
            }
        } else {
            recomputeMeasurementsSync();
        }
    }
    notifyChanged(true);
    if (!measurements_.empty()) {
        if (onMeasurementsChanged) onMeasurementsChanged();
        if (onMetrologyRecomputeNeeded) onMetrologyRecomputeNeeded();
    }
}

bool ImageDocument::markSavedToFile(const QString &savedPath,
                                    std::uint64_t savedBufferId,
                                    std::uint64_t expectedSourceEpoch) {
    if (expectedSourceEpoch != 0 && expectedSourceEpoch != sourceEpoch_) {
        return false;
    }
    const QString abs = QFileInfo(savedPath).absoluteFilePath();
    workingOutputPath_ = abs;
    rawImportOptions_.reset();
    if (sourceKind_ == DocumentSourceKind::Memory || sourceKind_ == DocumentSourceKind::None) {
        sourceKind_ = DocumentSourceKind::File;
        title_ = QFileInfo(abs).completeBaseName();
    }
    savedWorkingBufferId_ = savedBufferId;
    notifyChanged(false);
    return true;
}

proc::MeasurementItem *ImageDocument::findMeasurementMutable(std::uint64_t id) noexcept {
    for (auto &m : measurements_) {
        if (m.id == id) return &m;
    }
    return nullptr;
}

void ImageDocument::setPixelSpacingDirect(double mmPerPx) {
    pixelSpacingMm_ = std::max(0.0, mmPerPx);
    notifyChanged(false);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::setPixelSpacingUndoable(double mmPerPx) {
    const double clamped = std::max(0.0, mmPerPx);
    if (std::abs(pixelSpacingMm_ - clamped) < 1e-12) return;
    history_.pushAndExecute(std::make_unique<PixelSpacingDocCommand>(this, pixelSpacingMm_, clamped));
}

void ImageDocument::setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts) {
    edgeOptions_ = opts;
    ++metrologyInputVersion_;
    for (auto &m : measurements_) {
        if (m.kind == proc::MeasurementKind::Line) {
            m.autoEdgeEnabled = edgeOptions_.enabled;
        }
    }
    if (!onMetrologyRecomputeNeeded) {
        recomputeMeasurementsSync();
    }
    notifyChanged(false);
    if (onMeasurementsChanged) onMeasurementsChanged();
    if (onMetrologyRecomputeNeeded && !measurements_.empty()) {
        onMetrologyRecomputeNeeded();
    }
}

void ImageDocument::setEdgeDetectOptionsUndoable(const proc::EdgeDetectOptions &opts) {
    history_.pushAndExecute(std::make_unique<EdgeOptionsDocCommand>(this, edgeOptions_, opts));
}

void ImageDocument::setCnrReferenceId(std::uint64_t id) {
    if (cnrReferenceId_ == id) return;
    cnrReferenceId_ = id;
    ++metrologyInputVersion_;
    if (!onMetrologyRecomputeNeeded) {
        recomputeMeasurementsSync();
    }
    if (onMeasurementsChanged) onMeasurementsChanged();
    if (onMetrologyRecomputeNeeded && !measurements_.empty()) {
        onMetrologyRecomputeNeeded();
    }
}

void ImageDocument::addMeasurementDirect(proc::MeasurementItem item) {
    ++metrologyInputVersion_;
    if (!workingBuffer_.isNull()) {
        if (onMetrologyRecomputeNeeded) {
            // Pure-geometry update on UI thread (<1 us); pixel ROI/edge runs off-UI!
            if (item.kind != proc::MeasurementKind::Line || !item.edgeDetected) {
                proc::recomputeMeasurement(item, cv::Mat(), edgeOptions_);
            }
        } else {
            proc::recomputeMeasurement(item, workingBuffer_.analysisMat(), edgeOptions_);
        }
    }
    if (item.id == 0) {
        item.id = ++nextMeasurementId_;
    } else {
        nextMeasurementId_ = std::max(nextMeasurementId_, item.id);
    }
    measurements_.push_back(std::move(item));
    if (!onMetrologyRecomputeNeeded && cnrReferenceId_ != 0) {
        recomputeMeasurementsSync();
    }
    if (onMeasurementsChanged) onMeasurementsChanged();
    if (onMetrologyRecomputeNeeded && !workingBuffer_.isNull()) {
        onMetrologyRecomputeNeeded();
    }
}

void ImageDocument::replaceMeasurementDirect(const proc::MeasurementItem &item) {
    for (auto &m : measurements_) {
        if (m.id == item.id) {
            ++metrologyInputVersion_;
            m = item;
            if (!workingBuffer_.isNull()) {
                if (onMetrologyRecomputeNeeded) {
                    m.roiStats.valid = false;
                    m.roiStats.cnr = 0.0;
                    proc::recomputeMeasurement(m, cv::Mat(), edgeOptions_);
                } else {
                    proc::recomputeMeasurement(m, workingBuffer_.analysisMat(), edgeOptions_);
                }
            }
            if (!onMetrologyRecomputeNeeded && cnrReferenceId_ != 0) {
                recomputeMeasurementsSync();
            }
            if (onMeasurementsChanged) onMeasurementsChanged();
            if (onMetrologyRecomputeNeeded && !workingBuffer_.isNull()) {
                onMetrologyRecomputeNeeded();
            }
            return;
        }
    }
}

void ImageDocument::removeMeasurementDirect(std::uint64_t id) {
    auto it = std::remove_if(measurements_.begin(), measurements_.end(),
                             [id](const proc::MeasurementItem &m) { return m.id == id; });
    if (it != measurements_.end()) {
        ++metrologyInputVersion_;
        measurements_.erase(it, measurements_.end());
        const bool clearedCnr = (cnrReferenceId_ == id);
        if (clearedCnr) cnrReferenceId_ = 0;
        if (clearedCnr && !measurements_.empty()) {
            for (auto &m : measurements_) m.roiStats.cnr = 0.0;
        }
        if (onMeasurementsChanged) onMeasurementsChanged();
    }
}

void ImageDocument::setMeasurementsDirect(std::vector<proc::MeasurementItem> items, bool recompute) {
    ++metrologyInputVersion_;
    measurements_ = std::move(items);
    for (const auto &m : measurements_) {
        nextMeasurementId_ = std::max(nextMeasurementId_, m.id);
    }
    if (recompute) {
        if (!onMetrologyRecomputeNeeded) {
            recomputeMeasurementsSync();
        }
    }
    if (onMeasurementsChanged) onMeasurementsChanged();
    if (recompute && onMetrologyRecomputeNeeded && !measurements_.empty() && !workingBuffer_.isNull()) {
        onMetrologyRecomputeNeeded();
    }
}

void ImageDocument::applyPrecomputedMeasurements(std::vector<proc::MeasurementItem> items) {
    if (items.size() != measurements_.size()) {
        // Merge by measurement ID so concurrent user edits are not lost
        for (const auto &computed : items) {
            for (auto &dst : measurements_) {
                if (dst.id == computed.id && dst.points == computed.points) {
                    dst = computed;
                    break;
                }
            }
        }
    } else {
        bool allMatch = true;
        for (std::size_t i = 0; i < items.size(); ++i) {
            if (items[i].id != measurements_[i].id || items[i].points != measurements_[i].points) {
                allMatch = false;
                break;
            }
        }
        if (allMatch) {
            measurements_ = std::move(items);
        } else {
            for (const auto &computed : items) {
                for (auto &dst : measurements_) {
                    if (dst.id == computed.id && dst.points == computed.points) {
                        dst = computed;
                        break;
                    }
                }
            }
        }
    }
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageDocument::addMeasurementUndoable(proc::MeasurementItem item) {
    history_.pushAndExecute(std::make_unique<AddMeasurementDocCommand>(this, std::move(item)));
}

void ImageDocument::recordMeasurementModifiedUndoable(proc::MeasurementItem before,
                                                      proc::MeasurementItem after) {
    history_.pushAlreadyExecuted(
        std::make_unique<ModifyMeasurementDocCommand>(this, std::move(before), std::move(after)));
}

void ImageDocument::deleteMeasurementUndoable(std::uint64_t id) {
    for (const auto &m : measurements_) {
        if (m.id == id) {
            history_.pushAndExecute(std::make_unique<RemoveMeasurementDocCommand>(this, m));
            return;
        }
    }
}

void ImageDocument::clearMeasurementsUndoable() {
    if (measurements_.empty()) return;
    history_.pushAndExecute(std::make_unique<ClearMeasurementsDocCommand>(this, measurements_));
}

void ImageDocument::recomputeMeasurementsSync() {
    if (measurements_.empty() || workingBuffer_.isNull()) return;
    const cv::Mat mat = workingBuffer_.analysisMat();
    for (auto &m : measurements_) {
        if (m.kind == proc::MeasurementKind::Line) {
            m.autoEdgeEnabled = edgeOptions_.enabled;
        }
        proc::recomputeMeasurement(m, mat, edgeOptions_);
    }
    const proc::RoiPixelStats *refStats = nullptr;
    if (cnrReferenceId_ != 0) {
        for (const auto &m : measurements_) {
            if (m.id == cnrReferenceId_ && m.roiStats.valid) {
                refStats = &m.roiStats;
                break;
            }
        }
    }
    for (auto &m : measurements_) {
        if (refStats && m.id != cnrReferenceId_ && m.roiStats.valid &&
            m.kind != proc::MeasurementKind::Profile) {
            m.roiStats.cnr = proc::computeRoiCnr(m.roiStats, *refStats);
        } else {
            m.roiStats.cnr = 0.0;
        }
    }
}

bool ImageDocument::undo() {
    if (sourceKind_ == DocumentSourceKind::LiveStream) {
        if (history_.canUndo() && history_.topUndoModifiesPixels()) return false;
    }
    return history_.undo();
}

bool ImageDocument::redo() {
    if (sourceKind_ == DocumentSourceKind::LiveStream) {
        if (history_.canRedo() && history_.topRedoModifiesPixels()) return false;
    }
    return history_.redo();
}

bool ImageDocument::canUndo() const {
    if (!history_.canUndo()) return false;
    if (sourceKind_ == DocumentSourceKind::LiveStream && history_.topUndoModifiesPixels()) {
        return false;
    }
    return true;
}

bool ImageDocument::canRedo() const {
    if (!history_.canRedo()) return false;
    if (sourceKind_ == DocumentSourceKind::LiveStream && history_.topRedoModifiesPixels()) {
        return false;
    }
    return true;
}

QString ImageDocument::undoText() const { return canUndo() ? history_.undoText() : QString(); }
QString ImageDocument::redoText() const { return canRedo() ? history_.redoText() : QString(); }

std::size_t ImageDocument::uniqueHistoryMemoryBytes() const {
    std::unordered_set<std::uint64_t> seen;
    std::size_t total = 0;
    auto countBuf = [&](std::uint64_t id, std::size_t bytes) {
        if (id != 0 && seen.insert(id).second) {
            total += bytes;
        }
    };
    if (!rawBuffer_.isNull()) countBuf(rawBuffer_.bufferId(), rawBuffer_.byteCount());
    if (!workingBuffer_.isNull()) countBuf(workingBuffer_.bufferId(), workingBuffer_.byteCount());
    history_.forEachCommand([&](const IImageUndoCommand &cmd) {
        cmd.visitBufferFootprints(countBuf);
    });
    return total;
}

CachedBufferStats ImageDocument::statsForBuffer(const ImageBuffer &buf) const {
    if (buf.isNull()) return {};
    if (cachedStats_.valid && cachedStats_.bufferId == buf.bufferId()) {
        return cachedStats_;
    }
    cachedStats_ = computeBufferStats(buf, 256);
    return cachedStats_;
}

void ImageDocument::injectCachedStats(CachedBufferStats stats) const {
    if (stats.valid && stats.bufferId != 0) {
        cachedStats_ = std::move(stats);
    }
}

QJsonObject ImageDocument::sourceDescriptor() const {
    QJsonObject source;
    if (sourceKind_ == DocumentSourceKind::None ||
        sourceKind_ == DocumentSourceKind::LiveStream ||
        sourceKind_ == DocumentSourceKind::Memory) {
        // Discarded/transient Memory documents and LiveStreams are NOT persisted as pixel sources!
        return source;
    }
    const QString effectivePath = effectiveFilePath();
    if (!workingOutputPath_.isEmpty()) {
        // Saved working file restores directly from the saved lossless file reference!
        source.insert(QStringLiteral("kind"), QStringLiteral("file"));
        source.insert(QStringLiteral("path"), workingOutputPath_);
        source.insert(QStringLiteral("title"), title_);
        return source;
    }
    source.insert(QStringLiteral("kind"),
                  sourceKind_ == DocumentSourceKind::Sample ? QStringLiteral("sample")
                                                            : QStringLiteral("file"));
    source.insert(QStringLiteral("path"), effectivePath);
    source.insert(QStringLiteral("title"), title_);
    if (sourceKind_ == DocumentSourceKind::Sample) {
        source.insert(QStringLiteral("index"), sampleIndex_);
    } else if (sourceKind_ == DocumentSourceKind::File && rawImportOptions_.has_value()) {
        const auto &ro = *rawImportOptions_;
        QJsonObject rawObj;
        rawObj.insert(QStringLiteral("width"), ro.width);
        rawObj.insert(QStringLiteral("height"), ro.height);
        rawObj.insert(QStringLiteral("pixelType"), static_cast<int>(ro.pixelType));
        rawObj.insert(QStringLiteral("bigEndian"), ro.bigEndian);
        rawObj.insert(QStringLiteral("headerBytes"), ro.headerBytes);
        rawObj.insert(QStringLiteral("sliceIndex"), ro.sliceIndex);
        rawObj.insert(QStringLiteral("pixelSpacingMm"), ro.pixelSpacingMm);
        source.insert(QStringLiteral("rawOptions"), rawObj);
    }
    return source;
}

void ImageDocument::notifyChanged(bool pixelsChanged) {
    if (onChanged) onChanged(pixelsChanged);
}

} // namespace ct::imaging
