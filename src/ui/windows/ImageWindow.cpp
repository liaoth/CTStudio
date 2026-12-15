#include "io/ImageCodecRegistry.h"
#include <QTemporaryDir>
#include "ui/windows/ImageWindow.h"

#include "AppSettings.h"
#include "ui/theme/IconManager.h"
#include "Logging.h"
#include "NotificationManager.h"
#include "ui/dialogs/RawImportDialog.h"
#include "ui/dialogs/UnsavedDocumentsDialog.h"
#include "TestImages.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QAction>
#include <QColorDialog>
#include <QCoreApplication>
#include <QDir>
#include <QFileDialog>
#include <QFileInfo>
#include <QGridLayout>
#include <QFrame>
#include <QHBoxLayout>
#include <QImageWriter>
#include <QJsonValue>
#include <QLabel>
#include <QMenu>
#include <QMessageBox>
#include <QMetaObject>
#include <QPointer>
#include <QResizeEvent>
#include <QSaveFile>
#include <QScrollBar>
#include <QSignalBlocker>
#include <QSizePolicy>
#include <QSpinBox>
#include <QStandardPaths>
#include <QStyle>
#include <QProxyStyle>
#include <QStyleFactory>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct {
namespace {

QString fileDisplayName(const QString &path) {
    if (path.isEmpty()) return {};
    return QFileInfo(path).fileName();
}

QImage normalize16To8Bit(const QImage &src) {
    if (src.isNull() || src.format() != QImage::Format_Grayscale16) {
        return src;
    }
    quint16 minVal = std::numeric_limits<quint16>::max();
    quint16 maxVal = 0;
    for (int y = 0; y < src.height(); ++y) {
        const auto *line = reinterpret_cast<const quint16 *>(src.constScanLine(y));
        for (int x = 0; x < src.width(); ++x) {
            minVal = std::min(minVal, line[x]);
            maxVal = std::max(maxVal, line[x]);
        }
    }
    QImage out(src.size(), QImage::Format_Grayscale8);
    if (out.isNull()) return {};
    if (maxVal == minVal) {
        out.fill(static_cast<quint8>(std::lround(minVal / 257.0)));
        return out;
    }
    const double scale = 255.0 / static_cast<double>(maxVal - minVal);
    for (int y = 0; y < src.height(); ++y) {
        const auto *in = reinterpret_cast<const quint16 *>(src.constScanLine(y));
        auto *dst = out.scanLine(y);
        for (int x = 0; x < src.width(); ++x) {
            dst[x] = static_cast<quint8>(
                std::clamp<long>(std::lround((in[x] - minVal) * scale), 0, 255));
        }
    }
    return out;
}

bool isSameFilePath(const QString &a, const QString &b) {
    if (a.isEmpty() || b.isEmpty()) return false;
    const QFileInfo fa(a);
    const QFileInfo fb(b);
    if (fa.absoluteFilePath().compare(fb.absoluteFilePath(), Qt::CaseInsensitive) == 0) {
        return true;
    }
    if (fa.exists() && fb.exists()) {
        const QString ca = fa.canonicalFilePath();
        const QString cb = fb.canonicalFilePath();
        if (!ca.isEmpty() && ca.compare(cb, Qt::CaseInsensitive) == 0) {
            return true;
        }
    }
    return false;
}

bool writeAndVerifyLosslessWorkingFile(const QString &path,
                                       const imaging::ImageBuffer &workingBuf,
                                       double pixelSpacingMm,
                                       const ImageCanvas::ViewState &vs,
                                       const QString &originalSourcePath,
                                       QString *error) {
    if (error) error->clear();
    if (workingBuf.isNull()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "No working image data to save");
        return false;
    }
    if (path.isEmpty()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Save path is empty");
        return false;
    }
    if (isSameFilePath(path, originalSourcePath)) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Overwriting the original imported source file is prohibited; please Save As a new file");
        return false;
    }
    const QFileInfo target(path);
    const QString suffix = target.suffix().toLower();
    if (suffix != QStringLiteral("png") &&
        suffix != QStringLiteral("tif") && suffix != QStringLiteral("tiff")) {
        if (error) {
            *error = QCoreApplication::translate("CtStudio", "Saving working pixel edits requires a lossless format (.tif / .png)");
        }
        return false;
    }
    if (!QDir().mkpath(target.absolutePath())) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Failed to create directory: %1").arg(target.absolutePath());
        return false;
    }

    if (auto d = workingBuf.native; d && d->counts.isNull()) {
        if (suffix == "png" || !io::ImageCodecRegistry::supports("tif", d->type)) {
            if (error)
                *error = QCoreApplication::translate(
                    "CtStudio",
                    "This format cannot losslessly save original pixels. Use Batch Conversion to choose a target pixel type.");
            return false;
        }
        QTemporaryDir temp(target.dir().filePath(".ct-save-XXXXXX"));
        if (!temp.isValid())
            return false;
        const auto staged = temp.filePath("pixels.tif");
        io::EncodedImage a;
        a.geometry = *d;
        a.bytes = d->storage;
        QString reason;
        io::LoadedCtImage verified;
        if (!io::ImageCodecRegistry::write(staged, a, reason) ||
            !io::loadCtImageFile(staged, &verified, &reason) || !verified.native ||
            verified.native->type != d->type || verified.native->storage != d->storage) {
            if (error)
                *error = reason;
            return false;
        }
        QFile file(staged);
        QSaveFile output(path);
        if (!file.open(QIODevice::ReadOnly) || !output.open(QIODevice::WriteOnly))
            return false;
        while (!file.atEnd()) {
            const auto bytes = file.read(1024 * 1024);
            if (bytes.isEmpty() || output.write(bytes) != bytes.size())
                return false;
        }
        return output.commit();
    }
    const QImage image = workingBuf.toQImage();
    if (image.isNull()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Failed to convert working image data");
        return false;
    }

    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        io::SaveLosslessTiffOptions opts;
        opts.validBits = (image.format() == QImage::Format_Grayscale16) ? workingBuf.validBits() : 8;
        opts.pixelSpacingMm = pixelSpacingMm;
        opts.windowCenter = vs.center;
        opts.windowWidth = vs.width;
        opts.gamma = vs.gamma;
        opts.invert = vs.invert;
        if (!io::saveLosslessTiffFile(path, image, opts, error)) return false;
    } else {
        QSaveFile outFile(path);
        if (!outFile.open(QIODevice::WriteOnly)) {
            if (error) *error = QCoreApplication::translate("CtStudio", "Cannot open output file: %1").arg(outFile.errorString());
            return false;
        }
        QImageWriter writer(&outFile, QByteArrayLiteral("png"));
        if (!writer.write(image)) {
            outFile.cancelWriting();
            if (error) *error = writer.errorString();
            return false;
        }
        if (!outFile.commit()) {
            if (error) *error = QCoreApplication::translate("CtStudio", "Failed to commit file atomically: %1").arg(outFile.errorString());
            return false;
        }
    }

    // Mandatory read-back verification before marking document clean!
    io::LoadedCtImage verified;
    QString verifyErr;
    if (!io::loadCtImageFile(path, &verified, &verifyErr) || verified.image.isNull()) {
        if (error) {
            *error = QCoreApplication::translate("CtStudio", "Read-back verification after save failed: %1")
                         .arg(verifyErr.isEmpty() ? QCoreApplication::translate("CtStudio", "File unreadable") : verifyErr);
        }
        return false;
    }
    if (verified.image.size() != image.size()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Read-back verification after save failed: image dimensions mismatch");
        return false;
    }
    const bool expect16 = (image.format() == QImage::Format_Grayscale16);
    const bool got16 = (verified.image.format() == QImage::Format_Grayscale16);
    if (expect16 && !got16) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Read-back verification after save failed: 16-bit depth lost");
        return false;
    }
    return true;
}

ImageWindow::SourceKind toWindowSourceKind(imaging::DocumentSourceKind k) {
    switch (k) {
    case imaging::DocumentSourceKind::File: return ImageWindow::SourceKind::File;
    case imaging::DocumentSourceKind::Sample: return ImageWindow::SourceKind::Sample;
    case imaging::DocumentSourceKind::Memory: return ImageWindow::SourceKind::Memory;
    case imaging::DocumentSourceKind::LiveStream: return ImageWindow::SourceKind::LiveStream;
    case imaging::DocumentSourceKind::None:
    default: return ImageWindow::SourceKind::None;
    }
}
} // namespace

ImageWindow::ImageWindow(QString id, QWidget *parent)
    : QWidget(parent),
      id_(std::move(id)),
      document_(std::make_unique<imaging::ImageDocument>(id_)) {
    setObjectName(QStringLiteral("ImageWindow"));

    const auto &s = AppSettings::instance();
    document_->setPixelSpacingDirect(s.defaultPixelSpacingMm());
    proc::EdgeDetectOptions eo{};
    eo.enabled = s.edgeDetectEnabled();
    eo.mode = static_cast<proc::EdgeDetectorMode>(s.edgeDetectMode());
    eo.bandWidthPx = s.edgeDetectBandWidth();
    eo.smoothSigma = s.edgeDetectSmoothSigma();
    eo.gradientThresholdRatio = s.edgeDetectThresholdRatio();
    eo.polarity = static_cast<proc::EdgePolarity>(s.edgeDetectPolarity());
    document_->setEdgeDetectOptionsDirect(eo);

    document_->onHistoryChanged = [this]() {
        updateStatus();
        notifyTitleChanged();
        if (onHistoryChanged) onHistoryChanged();
    };

    buildUi();

    document_->onChanged = [this](bool pixelsChanged) {
        if (pixelsChanged) clearFilterPreview();
        if (canvas_ && !syncingScrollBars_) {
            canvas_->refreshPresentationFromDocument(pixelsChanged);
        }
        updateStatus();
        notifyTitleChanged();
    };
    document_->onMeasurementsChanged = [this]() {
        if (livePipeline_ && document_) {
            requiredLiveMetrologyVer_ = livePipeline_->updateMetrologySnapshot(
                document_->measurements(), document_->edgeDetectOptions(), document_->cnrReferenceId());
        }
        if (canvas_) {
            const auto selId = canvas_->selectedMeasurementId();
            if (selId != 0 && document_ && !document_->findMeasurementMutable(selId)) {
                canvas_->setSelectedMeasurementId(0);
            } else {
                canvas_->invalidateOverlay();
                if (canvas_->onMeasurementsChanged) canvas_->onMeasurementsChanged();
            }
        }
    };
    document_->onMetrologyRecomputeNeeded = [this]() {
        scheduleAsyncMetrologyRecompute();
    };

    updateStatus();
}

ImageWindow::~ImageWindow() {
    activeJobId_ = 0;
    filterPreviewJob_.cancelToken.cancel();
    finishAllScopedTasks();
    stopLivePipelineAsync();
    if (document_) {
        imaging::ImageProcessingRuntime::instance().unregisterDocument(document_->instanceId());
    }
}

// ============================================================================
// Per-Document Undo / Redo & Non-Destructive Processing
// ============================================================================

bool ImageWindow::isDirty() const noexcept {
    return document_ && document_->isDirty();
}

bool ImageWindow::isLiveStream() const noexcept {
    return document_ && document_->isLiveStream();
}

QString ImageWindow::sourcePath() const {
    return document_ ? document_->effectiveFilePath() : QString();
}

QString ImageWindow::originalSourcePath() const {
    return document_ ? document_->originalSourcePath() : QString();
}

QString ImageWindow::workingOutputPath() const {
    return document_ ? document_->workingOutputPath() : QString();
}

ImageWindow::SourceKind ImageWindow::sourceKind() const {
    return document_ ? toWindowSourceKind(document_->sourceKind()) : SourceKind::None;
}

int ImageWindow::sampleIndex() const {
    return document_ ? document_->sampleIndex() : -1;
}

ImageHistoryStack &ImageWindow::history() {
    return document_->history();
}

std::uint64_t ImageWindow::documentInstanceId() const noexcept {
    return document_ ? document_->instanceId() : 0;
}

std::uint64_t ImageWindow::contentVersion() const noexcept {
    return document_ ? document_->contentVersion() : 0;
}

bool ImageWindow::undo() {
    if (!document_) return false;
    const std::uint64_t beforeVer = document_->contentVersion();
    const bool ok = document_->undo();
    if (ok && document_->contentVersion() != beforeVer) {
        cancelRunningFilter();
    }
    return ok;
}

bool ImageWindow::redo() {
    if (!document_) return false;
    const std::uint64_t beforeVer = document_->contentVersion();
    const bool ok = document_->redo();
    if (ok && document_->contentVersion() != beforeVer) {
        cancelRunningFilter();
    }
    return ok;
}

bool ImageWindow::canUndo() const { return document_ && document_->canUndo(); }
bool ImageWindow::canRedo() const { return document_ && document_->canRedo(); }
QString ImageWindow::undoText() const { return document_ ? document_->undoText() : QString(); }
QString ImageWindow::redoText() const { return document_ ? document_->redoText() : QString(); }

// ============================================================================
// Standard Image Operations
// ============================================================================

void ImageWindow::applyInvert() {
    if (!canvas_ || !canvas_->hasImage()) return;
    const auto state = canvas_->viewState();
    canvas_->applyWindowLevel(state.center, state.width, state.gamma,
                              invert_ && invert_->isChecked());
}

void ImageWindow::resetWindowLevel() {
    if (!canvas_ || !canvas_->hasImage()) return;
    canvas_->applyWindowLevelFullTypeRange();
    auto st = canvas_->viewState();
    const double defaultGamma = std::clamp(AppSettings::instance().defaultGamma(), 0.05, 10.0);
    canvas_->applyWindowLevel(st.center, st.width, defaultGamma,
                              invert_ && invert_->isChecked());
}

bool ImageWindow::hasImage() const {
    return document_ && document_->hasImage();
}

bool ImageWindow::openFile(const QString &path, const QString &title,
                           QString *error) {
    if (!canvas_ || !document_) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Image canvas not initialized");
        return false;
    }
    // Decode BEFORE disrupting any currently loaded document or live stream (P1-23).
    io::LoadedCtImage loaded;
    QString loadError;
    if (!io::loadCtImageFile(path, &loaded, &loadError)) {
        if (!hasImage()) {
            setErrorStatus(loadError);
        }
        if (error) *error = loadError;
        return false;
    }
    return openDecoded(path, title, loaded);
}

bool ImageWindow::openDecoded(const QString &path, const QString &title, const io::LoadedCtImage &loaded) {
    if (!document_ || !canvas_ || loaded.image.isNull())
        return false;
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const QString resolvedTitle = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::File,
                                   path, resolvedTitle, -1,
                                   AppSettings::instance().defaultPixelSpacingMm());
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    ct::logging::info("image",
                      "打开图像 window={} file={} size={}x{} format={}",
                      id_.toStdString(), sourcePath().toStdString(),
                      canvas_->imageSize().width(), canvas_->imageSize().height(),
                      canvas_->formatDescription().toStdString());
    return true;
}

bool ImageWindow::openRawFile(const QString &path, const io::RawImportOptions &opts,
                              const QString &title, QString *error) {
    if (!canvas_ || !document_) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Image canvas not initialized");
        return false;
    }
    // Decode BEFORE disrupting any currently loaded document or live stream (P1-23).
    io::LoadedCtImage loaded;
    QString loadError;
    if (!io::loadRawBinaryImage(path, opts, &loaded, &loadError)) {
        if (!hasImage()) {
            setErrorStatus(loadError);
        }
        if (error) *error = loadError;
        return false;
    }
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const QString resolvedTitle = title.isEmpty() ? QFileInfo(path).completeBaseName() : title;
    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::File,
                                   path, resolvedTitle, -1,
                                   AppSettings::instance().defaultPixelSpacingMm());
    document_->setRawImportOptions(opts);
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    return true;
}

bool ImageWindow::openSample(int index, QString *error) {
    if (index < 0 || index >= demo::kSampleCount) {
        const QString detail =
            QCoreApplication::translate("CtStudio", "Invalid sample image index: %1 (valid range 0..%2)")
                .arg(index)
                .arg(demo::kSampleCount - 1);
        setErrorStatus(detail);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                QCoreApplication::translate("CtStudio", "Sample #%1").arg(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = detail;
        return false;
    }
    const QString directory =
        QStandardPaths::writableLocation(QStandardPaths::AppLocalDataLocation) +
        QStringLiteral("/samples");
    QString sampleError;
    const auto paths = demo::ensureSampleImages(directory, &sampleError);
    if (paths.isEmpty() || index >= paths.size()) {
        if (sampleError.isEmpty()) {
            sampleError = QCoreApplication::translate("CtStudio", "Sample image #%1 file missing").arg(index);
        }
        setErrorStatus(sampleError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                demo::sampleTitle(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = sampleError;
        return false;
    }
    cancelRunningFilter();
    stopLivePipelineAsync();
    io::LoadedCtImage loaded;
    QString loadError;
    const QString samplePath = paths.at(index);
    if (!io::loadCtImageFile(samplePath, &loaded, &loadError)) {
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, samplePath,
                demo::sampleTitle(index), index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = loadError;
        return false;
    }
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromLoadedImage(loaded, imaging::DocumentSourceKind::Sample,
                                   samplePath, demo::sampleTitle(index), index,
                                   AppSettings::instance().defaultPixelSpacingMm());
    canvas_->syncFromDocument(true, &loaded);
    syncingScrollBars_ = prevSync;

    updateScrollBars();
    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateStatus();
    notifyTitleChanged();
    return true;
}

void ImageWindow::openInMemoryImage(const QImage &image, const QString &title,
                                    const QString &meta, bool markDirty) {
    if (image.isNull()) return;
    auto buf = imaging::ImageBuffer::fromQImage(image);
    openInMemoryBuffer(std::move(buf), title, QString(), meta, markDirty);
}

void ImageWindow::openInMemoryBuffer(imaging::ImageBuffer buffer, const QString &title,
                                     const QString &formatDescription,
                                     const QString &meta, bool markDirty) {
    if (!canvas_ || !document_ || buffer.isNull()) return;
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromMemoryBuffer(std::move(buffer), title, formatDescription, meta, markDirty);
    canvas_->syncFromDocument(true);
    syncingScrollBars_ = prevSync;

    if (AppSettings::instance().fitNewImageWindow()) {
        canvas_->fitToWindow();
    } else {
        canvas_->actualSize();
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateScrollBars();
    updateStatus();
    notifyTitleChanged();
}

void ImageWindow::openFrozenSnapshot(const imaging::FrozenSnapshotData &snapshot,
                                     const ImageCanvas::ViewState &viewState) {
    if (!canvas_ || !document_ || snapshot.rawBuffer.isNull()) return;
    cancelRunningFilter();
    stopLivePipelineAsync();
    liveRecursiveFilter_.reset();
    liveSlidingAvgFilter_.reset();
    hasError_ = false;
    statusError_.clear();

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->loadFromFrozenSnapshot(snapshot);
    canvas_->syncFromDocument(false);
    canvas_->setViewState(viewState, false);
    syncingScrollBars_ = prevSync;

    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(canvas_->viewState().invert);
    }
    updateScrollBars();
    updateStatus();
    notifyTitleChanged();
}

void ImageWindow::updateLiveStreamFrame(int width, int height,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &streamTitle,
                                        const QString &streamMeta) {
    if (!canvas_ || !document_ || !pixels || width <= 0 || height <= 0) return;
    hasError_ = false;
    statusError_.clear();

    const QString prevTitle = document_->title();
    const QSize prevSize = canvas_->imageSize();
    const bool wasEmpty = !canvas_->hasImage();

    const cv::Mat rawView(height, width, CV_16UC1, const_cast<std::uint16_t *>(pixels));
    auto rawBuf = imaging::ImageBuffer::fromCvMatCopy(
        rawView, std::clamp(validBits, 8, 16),
        imaging::IntensitySemantics::RawDetectorCounts);

    imaging::LiveFrameBundle bundle;
    bundle.rawBuffer = rawBuf;
    bundle.processedBuffer = rawBuf;
    bundle.hasProcessed = false;
    bundle.streamTitle = streamTitle;
    bundle.streamMeta = streamMeta;
    bundle.formatDescription = QStringLiteral("Mono%1 Live").arg(validBits);

    const bool anyCalib = liveCalibOpts_.enableDark || liveCalibOpts_.enableFlat || liveCalibOpts_.enableDefect;
    if (anyCalib || liveSlidingAvgEnabled_ || liveRecursiveEnabled_) {
        cv::Mat curMat = rawBuf.readOnlyMatView();
        QStringList tags;
        if (anyCalib) {
            const auto snap = proc::CalibrationWorkspace::instance().snapshot();
            if (snap.valid()) {
                curMat = proc::applyCalibrationPipeline(curMat, *snap.maps, liveCalibOpts_);
            }
            tags << QCoreApplication::translate("CtStudio", "Soft Calib");
        }
        if (liveSlidingAvgEnabled_) {
            curMat = liveSlidingAvgFilter_.pushFrame(curMat);
            tags << QCoreApplication::translate("CtStudio", "Avg(%1/%2)")
                        .arg(liveSlidingAvgFilter_.currentCount())
                        .arg(liveSlidingAvgFilter_.windowSize());
        }
        if (liveRecursiveEnabled_) {
            curMat = liveRecursiveFilter_.pushFrame(curMat);
            tags << QCoreApplication::translate("CtStudio", "Rec(%1f)").arg(liveRecursiveFilter_.frameCount());
        }
        if (!curMat.empty() && curMat.depth() == CV_16U) {
            const QString tagJoined = tags.join(QStringLiteral("+"));
            bundle.processedBuffer = imaging::ImageBuffer::fromCvMatCopy(
                curMat, validBits, imaging::IntensitySemantics::NormalizedLinear);
            bundle.hasProcessed = true;
            bundle.filterTag = tagJoined;
            bundle.streamMeta = streamMeta + QStringLiteral(" · ") + tagJoined;
            bundle.formatDescription = QStringLiteral("Mono%1 Live·%2").arg(validBits).arg(tagJoined);
        }
    }

    const bool prevSync = syncingScrollBars_;
    syncingScrollBars_ = true;
    document_->presentLiveFrameBundle(std::move(bundle));
    const bool sizeChanged = (canvas_->imageSize() != prevSize);
    const auto st = document_->statsForBuffer(canvas_->activeBuffer());
    canvas_->presentPreparedDisplay(QImage(), st, wasEmpty, sizeChanged);
    syncingScrollBars_ = prevSync;

    if (wasEmpty || sizeChanged) {
        updateStatus();
        updateScrollBars();
    } else {
        updateStatus();
    }
    if (!streamTitle.isEmpty() && prevTitle != document_->title()) {
        notifyTitleChanged();
    }
}

bool ImageWindow::restoreSource(const QJsonObject &source, QString *error) {
    const QString kind = source.value(QStringLiteral("kind")).toString();
    const QString title = source.value(QStringLiteral("title")).toString();
    const QString path = source.value(QStringLiteral("path")).toString();
    if (kind == QStringLiteral("sample")) {
        const int index = source.value(QStringLiteral("index")).toInt(-1);
        QString loadError;
        if (openSample(index, &loadError)) return true;
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::Sample, QString(),
                title.isEmpty() ? QCoreApplication::translate("CtStudio", "Sample #%1").arg(index) : title, index);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = loadError;
        return false;
    }
    if (kind == QStringLiteral("file")) {
        QString loadError;
        const auto rawVal = source.value(QStringLiteral("rawOptions"));
        if (rawVal.isObject()) {
            const auto rawObj = rawVal.toObject();
            io::RawImportOptions ro;
            ro.width = rawObj.value(QStringLiteral("width")).toInt(ro.width);
            ro.height = rawObj.value(QStringLiteral("height")).toInt(ro.height);
            const int pt = rawObj.value(QStringLiteral("pixelType")).toInt(static_cast<int>(ro.pixelType));
            if (pt >= static_cast<int>(io::RawPixelType::UInt8) &&
                pt <= static_cast<int>(io::RawPixelType::Int32)) {
                ro.pixelType = static_cast<io::RawPixelType>(pt);
            }
            ro.bigEndian = rawObj.value(QStringLiteral("bigEndian")).toBool(ro.bigEndian);
            ro.headerBytes = rawObj.value(QStringLiteral("headerBytes")).toInt(ro.headerBytes);
            ro.sliceIndex = rawObj.value(QStringLiteral("sliceIndex")).toInt(ro.sliceIndex);
            ro.pixelSpacingMm = rawObj.value(QStringLiteral("pixelSpacingMm")).toDouble(ro.pixelSpacingMm);
            if (openRawFile(path, ro, title, &loadError)) return true;
        } else {
            if (openFile(path, title, &loadError)) return true;
        }
        setErrorStatus(loadError);
        if (document_) {
            document_->setErrorPlaceholder(
                imaging::DocumentSourceKind::File, path,
                title.isEmpty() ? QFileInfo(path).completeBaseName() : title, -1);
        }
        updateStatus();
        notifyTitleChanged();
        if (error) *error = loadError;
        return false;
    }
    const QString detail =
        QCoreApplication::translate("CtStudio", "Invalid image source in layout (kind=%1)").arg(kind);
    setErrorStatus(detail);
    if (error) *error = detail;
    return false;
}

QJsonObject ImageWindow::sourceDescriptor() const {
    return document_ ? document_->sourceDescriptor() : QJsonObject{};
}

QJsonObject ImageWindow::viewStateJson() const {
    const auto state = canvas_ ? canvas_->viewState() : ImageCanvas::ViewState{};
    QJsonObject object;
    object.insert(QStringLiteral("zoom"), state.zoom);
    object.insert(QStringLiteral("panX"), state.panX);
    object.insert(QStringLiteral("panY"), state.panY);
    object.insert(QStringLiteral("center"), state.center);
    object.insert(QStringLiteral("width"), state.width);
    object.insert(QStringLiteral("gamma"), state.gamma);
    object.insert(QStringLiteral("invert"), state.invert);
    if (canvas_) {
        object.insert(QStringLiteral("pixelSpacingMm"), canvas_->pixelSpacingMm());
        const auto eo = canvas_->edgeDetectOptions();
        QJsonObject edgeJson;
        edgeJson.insert(QStringLiteral("enabled"), eo.enabled);
        edgeJson.insert(QStringLiteral("mode"), static_cast<int>(eo.mode));
        edgeJson.insert(QStringLiteral("bandWidthPx"), eo.bandWidthPx);
        edgeJson.insert(QStringLiteral("smoothSigma"), eo.smoothSigma);
        edgeJson.insert(QStringLiteral("gradientThresholdRatio"), eo.gradientThresholdRatio);
        edgeJson.insert(QStringLiteral("polarity"), static_cast<int>(eo.polarity));
        object.insert(QStringLiteral("edgeOptions"), edgeJson);
    }
    return object;
}

void ImageWindow::restoreViewState(const QJsonObject &state) {
    if (!canvas_) return;
    ImageCanvas::ViewState value = canvas_->viewState();
    value.zoom = state.value(QStringLiteral("zoom")).toDouble(value.zoom);
    value.panX = state.value(QStringLiteral("panX")).toDouble(value.panX);
    value.panY = state.value(QStringLiteral("panY")).toDouble(value.panY);
    value.center = state.value(QStringLiteral("center")).toDouble(value.center);
    value.width = state.value(QStringLiteral("width")).toDouble(value.width);
    value.gamma = state.value(QStringLiteral("gamma")).toDouble(value.gamma);
    value.invert = state.value(QStringLiteral("invert")).toBool(value.invert);
    canvas_->setViewState(value, false);
    if (state.contains(QStringLiteral("pixelSpacingMm"))) {
        canvas_->setPixelSpacingMmDirect(
            state.value(QStringLiteral("pixelSpacingMm")).toDouble(canvas_->pixelSpacingMm()));
    }
    if (state.value(QStringLiteral("edgeOptions")).isObject()) {
        const auto eoObj = state.value(QStringLiteral("edgeOptions")).toObject();
        auto eo = canvas_->edgeDetectOptions();
        eo.enabled = eoObj.value(QStringLiteral("enabled")).toBool(eo.enabled);
        eo.mode = static_cast<proc::EdgeDetectorMode>(
            eoObj.value(QStringLiteral("mode")).toInt(static_cast<int>(eo.mode)));
        eo.bandWidthPx = eoObj.value(QStringLiteral("bandWidthPx")).toInt(eo.bandWidthPx);
        eo.smoothSigma = eoObj.value(QStringLiteral("smoothSigma")).toDouble(eo.smoothSigma);
        eo.gradientThresholdRatio = eoObj.value(QStringLiteral("gradientThresholdRatio"))
                                        .toDouble(eo.gradientThresholdRatio);
        eo.polarity = static_cast<proc::EdgePolarity>(
            eoObj.value(QStringLiteral("polarity")).toInt(static_cast<int>(eo.polarity)));
        canvas_->setEdgeDetectOptionsDirect(eo);
    }
    if (invert_) {
        const QSignalBlocker blocker(invert_);
        invert_->setChecked(value.invert);
    }
    updateStatus();
    updateScrollBars();
}

QString ImageWindow::rawTitle() const {
    const QString t = document_ ? document_->title() : QString();
    return t.isEmpty() ? QCoreApplication::translate("CtStudio", "Untitled Image") : t;
}

QString ImageWindow::displayTitle() const {
    QString title = document_ ? document_->displayTitleWithDirtyMarker()
                              : QCoreApplication::translate("CtStudio", "Untitled Image");
    if (hasError_) title += QCoreApplication::translate("CtStudio", " (Unavailable)");
    return title;
}

void ImageWindow::setDisplayTitle(const QString &title) {
    if (document_) document_->setTitle(title);
    updateStatus();
    notifyTitleChanged();
}

QString ImageWindow::statusText() const {
    if (hasError_) return statusError_;
    if (!hasImage()) return QCoreApplication::translate("CtStudio", "No image opened");
    const auto state = canvas_->viewState();
    const auto &buf = canvas_->activeBuffer();
    if (auto d = buf.native) {
        auto number = [](double v) { return QString::number(v, 'g', 12); };
        const bool useCal = canvas_->useCalibratedDisplay() && d->hasCalibration();
        const double slope = useCal ? d->slope : 1.0;
        const double intercept = useCal ? d->intercept : 0.0;
        double actualLo = d->low * slope + intercept;
        double actualHi = d->high * slope + intercept;
        if (slope < 0.0) std::swap(actualLo, actualHi);
        const double dispW = state.width * std::abs(slope);
        const double dispL = state.center * slope + intercept;
        const QString rangeStr = d->finite
                                     ? (number(actualLo) + QStringLiteral("～") + number(actualHi))
                                     : QStringLiteral("—");
        const QString typeStr = d->isFloat()
                                    ? QStringLiteral("±3.4e38")
                                    : (number(d->minimum()) + QStringLiteral("～") + number(d->maximum()));
        QString out = QCoreApplication::translate(
                          "CtStudio",
                          "%1 × %2 | %3 | %4-bit | Type %5 | Actual %6 | W %7 | L %8")
                          .arg(d->width)
                          .arg(d->height)
                          .arg(QString::fromLatin1(io::pixelInfo(d->type).name))
                          .arg(d->bits)
                          .arg(typeStr, rangeStr, number(dispW), number(dispL));
        if (useCal) {
            out += d->unit.isEmpty() ? QStringLiteral(" [Cal]") : (QStringLiteral(" [") + d->unit + QStringLiteral("]"));
        }
        return out;
    }
    const QString sp = sourcePath();
    const QString name = sp.isEmpty() ? rawTitle() : fileDisplayName(sp);
    QString suffix;
    if (state.invert) suffix = QCoreApplication::translate("CtStudio", " · Inverted");
    return QCoreApplication::translate("CtStudio", "%1 · %2×%3 · %4 · Zoom %5% · L %6 · W %7 · γ %8%9")
        .arg(name)
        .arg(canvas_->imageSize().width())
        .arg(canvas_->imageSize().height())
        .arg(canvas_->formatDescription())
        .arg(state.zoom * 100.0, 0, 'f', 1)
        .arg(state.center, 0, 'g', 6)
        .arg(state.width, 0, 'g', 6)
        .arg(state.gamma, 0, 'g', 4)
        .arg(suffix);
}

void ImageWindow::openFileDialog() {
    auto proceedOpen = [this, selfGuard = QPointer<ImageWindow>(this)]() {
        if (!selfGuard) return;
        QString startDirectory = AppSettings::instance().lastImageDirectory();
        if (!startDirectory.isEmpty() && !QFileInfo(startDirectory).isDir()) {
            startDirectory.clear();
        }
        const QStringList paths = QFileDialog::getOpenFileNames(
            this, QCoreApplication::translate("CtStudio", "Open CT / Image (Multi-select supported)"), startDirectory,
            io::openImageDialogFilter());
        if (!selfGuard || paths.isEmpty()) return;

        const QString first = paths.first();
        QString error;
        bool opened = false;
        if (io::isRawBinaryPath(first) || !io::isSupportedImagePath(first)) {
            RawImportDialog dlg(first, this);
            const int rc = dlg.exec();
            if (!selfGuard) return;
            if (rc == QDialog::Accepted) {
                opened = openRawFile(first, dlg.options(), QString(), &error);
            } else {
                return;
            }
        } else {
            opened = openFile(first, QString(), &error);
        }
        if (opened) {
            AppSettings::instance().setLastImageDirectory(QFileInfo(first).absolutePath());
            AppSettings::instance().save();
        } else if (!error.isEmpty()) {
            ct::logging::warn("image", "打开图像失败 file={} error={}",
                              first.toStdString(), error.toStdString());
            NotificationManager::instance().notify(QCoreApplication::translate("CtStudio", "Open Image Failed"), error);
        }
        if (paths.size() > 1 && onOpenAdditionalFiles) {
            onOpenAdditionalFiles(paths.mid(1));
        }
    };

    if (!isDirty()) {
        proceedOpen();
        return;
    }

    cancelRunningFilter();
    const std::uint64_t expectedInstId = documentInstanceId();
    const std::uint64_t expectedVer = contentVersion();
    const std::uint64_t expectedBufId = document_ ? document_->workingBuffer().bufferId() : 0;

    UnsavedDocumentEntry entry;
    entry.documentId = id_;
    entry.displayName = rawTitle();
    entry.sourceKindText = (sourceKind() == SourceKind::Memory)
                               ? QCoreApplication::translate("CtStudio", "In-memory Result / Snapshot")
                               : QCoreApplication::translate("CtStudio", "Modified Working Image");
    entry.detailText = QStringLiteral("%1 × %2 · %3")
                           .arg(canvas_->imageSize().width())
                           .arg(canvas_->imageSize().height())
                           .arg(canvas_->formatDescription());
    UnsavedDocumentsDialog dlg(
        {entry},
        QCoreApplication::translate("CtStudio", "Save Changes Before Replacing Current Image"),
        QCoreApplication::translate("CtStudio", "This window has unsaved pixel edits; opening a new image here will discard them."),
        this);
    dlg.exec();
    const auto res = dlg.result();
    if (res.action == UnsavedPromptAction::Cancel) {
        return;
    }
    if (!document_ || documentInstanceId() != expectedInstId ||
        contentVersion() != expectedVer ||
        document_->workingBuffer().bufferId() != expectedBufId) {
        QMessageBox::information(this, QCoreApplication::translate("CtStudio", "Replace Image Aborted"),
                                 QCoreApplication::translate("CtStudio", "Image content changed during confirmation; replace canceled to preserve latest edits."));
        return;
    }
    if (res.action == UnsavedPromptAction::DiscardAll) {
        proceedOpen();
        return;
    }
    QPointer<ImageWindow> selfGuard(this);
    saveWorkingInteractiveAsync([selfGuard, expectedInstId, expectedVer, expectedBufId, proceedOpen](
                                    bool saved, bool canceled, const QString &err) {
        if (!selfGuard || !selfGuard->document_) return;
        if (canceled) return;
        if (!saved) {
            if (!err.isEmpty()) {
                QMessageBox::warning(selfGuard, QCoreApplication::translate("CtStudio", "Save Image Failed"), err);
            }
            return;
        }
        if (selfGuard->documentInstanceId() != expectedInstId ||
            selfGuard->contentVersion() != expectedVer ||
            selfGuard->document_->workingBuffer().bufferId() != expectedBufId ||
            selfGuard->isDirty()) {
            QMessageBox::information(
                selfGuard, QCoreApplication::translate("CtStudio", "Replace Image Aborted"),
                QCoreApplication::translate("CtStudio", "New edits occurred during save; replace canceled to preserve latest pixels."));
            return;
        }
        proceedOpen();
    });
}

void ImageWindow::updateScrollBars() {
    if (!canvas_ || !verticalScroll_ || !horizontalScroll_) return;
    const bool visible = canvas_->hasImage();
    if (!visible) {
        verticalScroll_->setVisible(false);
        horizontalScroll_->setVisible(false);
        if (scrollCorner_) scrollCorner_->setVisible(false);
        return;
    }

    const auto state = canvas_->viewState();
    const QSize imageSize = canvas_->imageSize();
    const int viewportWidth = canvas_->width();
    const int viewportHeight = canvas_->height();
    const double scaledW = imageSize.width() * state.zoom;
    const double scaledH = imageSize.height() * state.zoom;
    const int maxPanX = scaledW > viewportWidth ? qRound(scaledW * 0.5) : 0;
    const int maxPanY = scaledH > viewportHeight ? qRound(scaledH * 0.5) : 0;
    const int rangeX = 2 * maxPanX;
    const int rangeY = 2 * maxPanY;

    const QSignalBlocker blockH(horizontalScroll_);
    const QSignalBlocker blockV(verticalScroll_);
    syncingScrollBars_ = true;
    horizontalScroll_->setRange(0, rangeX);
    horizontalScroll_->setPageStep(qMax(1, viewportWidth));
    horizontalScroll_->setSingleStep(qMax(24, viewportWidth / 20));
    verticalScroll_->setRange(0, rangeY);
    verticalScroll_->setPageStep(qMax(1, viewportHeight));
    verticalScroll_->setSingleStep(qMax(24, viewportHeight / 20));
    horizontalScroll_->setValue(qBound(0, qRound(maxPanX - state.panX), rangeX));
    verticalScroll_->setValue(qBound(0, qRound(maxPanY - state.panY), rangeY));
    horizontalScroll_->setVisible(rangeX > 0);
    verticalScroll_->setVisible(rangeY > 0);
    if (scrollCorner_) scrollCorner_->setVisible(rangeX > 0 && rangeY > 0);
    syncingScrollBars_ = false;
}

QString ImageWindow::suggestedSavePath() const {
    QString directory = AppSettings::instance().exportDirectory();
    const QString sp = sourcePath();
    if (!sp.isEmpty()) {
        if (directory.isEmpty()) directory = QFileInfo(sp).absolutePath();
    }
    if (directory.isEmpty()) directory = AppSettings::instance().lastImageDirectory();
    if (directory.isEmpty())
        directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (directory.isEmpty()) directory = QDir::homePath();
    QString base = sp.isEmpty() ? rawTitle() : QFileInfo(sp).completeBaseName();
    if (base.isEmpty()) base = QCoreApplication::translate("CtStudio", "Image");
    QString suffix = AppSettings::instance().exportFormat();
    if (suffix == QStringLiteral("tiff")) suffix = QStringLiteral("tif");
    if (suffix == QStringLiteral("jpeg")) suffix = QStringLiteral("jpg");
    return QDir(directory).filePath(base + QCoreApplication::translate("CtStudio", "-export.") + suffix);
}

bool ImageWindow::isLosslessWorkingFormat(const QString &path) {
    const QString suffix = QFileInfo(path).suffix().toLower();
    return suffix == QStringLiteral("tif") ||
           suffix == QStringLiteral("tiff") ||
           suffix == QStringLiteral("png");
}

QString ImageWindow::suggestedLosslessSavePath() const {
    const QString derived = workingOutputPath();
    if (!derived.isEmpty()) return derived;
    QString directory = AppSettings::instance().exportDirectory();
    const QString sp = sourcePath();
    if (!sp.isEmpty() && directory.isEmpty()) {
        directory = QFileInfo(sp).absolutePath();
    }
    if (directory.isEmpty()) directory = AppSettings::instance().lastImageDirectory();
    if (directory.isEmpty())
        directory = QStandardPaths::writableLocation(QStandardPaths::PicturesLocation);
    if (directory.isEmpty()) directory = QDir::homePath();
    QString base = sp.isEmpty() ? rawTitle() : QFileInfo(sp).completeBaseName();
    base.remove(QStringLiteral(" *"));
    base.replace(QLatin1Char('/'), QLatin1Char('_'));
    base.replace(QLatin1Char('\\'), QLatin1Char('_'));
    base.replace(QLatin1Char(':'), QLatin1Char('_'));
    if (base.isEmpty()) base = QCoreApplication::translate("CtStudio", "Image");
    return QDir(directory).filePath(base + QCoreApplication::translate("CtStudio", "-processed.tif"));
}

bool ImageWindow::saveWorkingLosslessSync(const QString &path, QString *error) {
    if (!document_ || !canvas_ || !document_->hasImage()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "No image to save");
        return false;
    }
    const auto workingBuf = document_->workingBuffer();
    const std::uint64_t savedBufId = workingBuf.bufferId();
    const std::uint64_t savedSourceEpoch = document_->sourceEpoch();
    if (!writeAndVerifyLosslessWorkingFile(path, workingBuf, document_->pixelSpacingMm(),
                                           canvas_->viewState(), document_->originalSourcePath(),
                                           error)) {
        return false;
    }
    document_->markSavedToFile(path, savedBufId, savedSourceEpoch);
    ct::logging::info("image", "无损保存工作图并回读校验通过 window={} path={}",
                      id_.toStdString(), path.toStdString());
    return true;
}

void ImageWindow::saveWorkingLosslessAsync(
    const QString &path,
    std::function<void(bool ok, const QString &error)> done) {
    if (!document_ || !canvas_ || !document_->hasImage()) {
        if (done) done(false, QCoreApplication::translate("CtStudio", "No image to save"));
        return;
    }
    const auto workingBuf = document_->workingBuffer();
    const std::uint64_t savedBufId = workingBuf.bufferId();
    const std::uint64_t savedSourceEpoch = document_->sourceEpoch();
    const double spacing = document_->pixelSpacingMm();
    const auto vs = canvas_->viewState();
    const QString origPath = document_->originalSourcePath();
    QPointer<ImageWindow> selfGuard(this);

    imaging::JobSubmission sub;
    sub.lane = imaging::JobLane::FileIo;
    sub.documentId = id_;
    sub.documentInstanceId = document_->instanceId();
    sub.inputBuffer = workingBuf;
    sub.receiver = this;
    sub.work = [path, workingBuf, spacing, vs, origPath](
                   const imaging::JobExecutionContext &, imaging::JobOutcome &out) {
        QString err;
        const bool ok = writeAndVerifyLosslessWorkingFile(
            path, workingBuf, spacing, vs, origPath, &err);
        out.ok = ok;
        out.errorMessage = err;
    };
    const auto scoped = registerScopedTask(
        QCoreApplication::translate("CtStudio", "Save %1").arg(QFileInfo(path).fileName()), -1, {});
    sub.onCompleted = [selfGuard, path, savedBufId, savedSourceEpoch,
                       finishOnce = scoped.finishOnce, done = std::move(done)](
                          const imaging::JobOutcome &out) {
        if (finishOnce) finishOnce();
        if (!out.ok || out.canceled) {
            if (done) {
                done(false, out.errorMessage.isEmpty()
                                ? QCoreApplication::translate("CtStudio", "Save canceled or failed")
                                : out.errorMessage);
            }
            return;
        }
        if (!selfGuard || !selfGuard->document_ ||
            !selfGuard->document_->markSavedToFile(path, savedBufId, savedSourceEpoch)) {
            ct::logging::info("image", "丢弃过期保存回调（窗口图像来源已替换）window={} path={}",
                              selfGuard ? selfGuard->id_.toStdString() : std::string(),
                              path.toStdString());
            if (done) done(false, QCoreApplication::translate("CtStudio", "Window image was replaced before save completed"));
            return;
        }
        ct::logging::info("image", "异步无损保存并校验完成 window={} path={}",
                          selfGuard->id_.toStdString(), path.toStdString());
        if (done) done(true, QString());
    };
    if (!imaging::ImageProcessingRuntime::instance().submit(std::move(sub)).valid()) {
        if (scoped.finishOnce) scoped.finishOnce();
        if (done) done(false, QCoreApplication::translate("CtStudio", "I/O dispatch queue unavailable"));
    }
}

void ImageWindow::saveWorkingInteractiveAsync(
    std::function<void(bool saved, bool canceled, const QString &error)> done) {
    if (!document_ || !hasImage()) {
        if (done) done(false, false, QCoreApplication::translate("CtStudio", "No image to save"));
        return;
    }
    const QString existingDerived = workingOutputPath();
    if (!existingDerived.isEmpty() && isLosslessWorkingFormat(existingDerived) &&
        !isSameFilePath(existingDerived, originalSourcePath())) {
        saveWorkingLosslessAsync(existingDerived, [done = std::move(done)](bool ok, const QString &err) {
            if (done) done(ok, false, err);
        });
        return;
    }
    saveWorkingAsInteractiveAsync(std::move(done));
}

void ImageWindow::saveWorkingAsInteractiveAsync(
    std::function<void(bool saved, bool canceled, const QString &error)> done) {
    if (!document_ || !hasImage()) {
        if (done) done(false, false, QCoreApplication::translate("CtStudio", "No image to save"));
        return;
    }
    QString initialPath = suggestedLosslessSavePath();
    const QString filter = QCoreApplication::translate(
        "CtStudio", "Lossless TIFF (*.tif *.tiff);;16/8-bit Lossless PNG (*.png)");
    QPointer<ImageWindow> selfGuard(this);
    while (true) {
        if (!selfGuard || !document_ || !hasImage()) {
            if (done) done(false, true, QString());
            return;
        }
        QString selected = QFileDialog::getSaveFileName(
            this, QCoreApplication::translate("CtStudio", "Save Working Image Losslessly (%1)").arg(rawTitle()), initialPath, filter);
        if (!selfGuard || !document_ || !hasImage()) {
            if (done) done(false, true, QString());
            return;
        }
        if (selected.isEmpty()) {
            if (done) done(false, true, QString());
            return;
        }
        if (QFileInfo(selected).suffix().isEmpty()) {
            selected += QStringLiteral(".tif");
        }
        if (!isLosslessWorkingFormat(selected)) {
            QMessageBox::warning(
                this, QCoreApplication::translate("CtStudio", "Save Working Image"),
                QCoreApplication::translate("CtStudio", "To avoid losing 16-bit pixel precision, saving edits must use a lossless format (.tif / .png)."));
            if (!selfGuard) {
                if (done) done(false, true, QString());
                return;
            }
            initialPath = selected;
            continue;
        }
        if (isSameFilePath(selected, originalSourcePath())) {
            QMessageBox::warning(
                this, QCoreApplication::translate("CtStudio", "Save Working Image"),
                QCoreApplication::translate("CtStudio", "Overwriting the original imported source file is prohibited; please Save As a new filename or directory."));
            if (!selfGuard) {
                if (done) done(false, true, QString());
                return;
            }
            initialPath = suggestedLosslessSavePath();
            continue;
        }
        AppSettings::instance().setExportDirectory(QFileInfo(selected).absolutePath());
        AppSettings::instance().save();
        saveWorkingLosslessAsync(selected, [done = std::move(done)](bool ok, const QString &err) {
            if (done) done(ok, false, err);
        });
        return;
    }
}

bool ImageWindow::saveImageToPath(const QString &path, ImageSaveContent content,
                                  QString *error) {
    if (error) error->clear();
    if (!canvas_ || !document_ || !canvas_->hasImage()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "No image to save");
        return false;
    }
    if (path.isEmpty()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Save path is empty");
        return false;
    }

    if (content == ImageSaveContent::SourcePixels && isLosslessWorkingFormat(path)) {
        // Lossless working-pixel save: atomic commit + read-back verification + updates saved version!
        return saveWorkingLosslessSync(path, error);
    }

    if (isSameFilePath(path, originalSourcePath())) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Cannot overwrite source file");
        return false;
    }

    const QFileInfo target(path);
    const QString suffix = target.suffix().toLower();
    auto resolveCurrentDisplayedImage = [&]() -> QImage {
        const auto vs = canvas_->viewState();
        if (canvas_->isDisplayMappingCurrent()) {
            return canvas_->displayImage();
        }
        return imaging::DisplayPreparationService::renderDisplayImage(
            canvas_->activeBuffer(), {vs.center, vs.width, vs.gamma, vs.invert});
    };
    if (suffix == QStringLiteral("tif") || suffix == QStringLiteral("tiff")) {
        // DisplayedImage exported to .tif — does NOT clear working-pixel dirty flag!
        const auto vs = canvas_->viewState();
        const QImage image = resolveCurrentDisplayedImage();
        io::SaveLosslessTiffOptions opts;
        opts.validBits = 8;
        opts.pixelSpacingMm = canvas_->pixelSpacingMm();
        opts.windowCenter = vs.center;
        opts.windowWidth = vs.width;
        opts.gamma = vs.gamma;
        opts.invert = vs.invert;
        if (!io::saveLosslessTiffFile(path, image, opts, error)) return false;
        ct::logging::info("image", "导出显示图 TIFF window={} path={}",
                          id_.toStdString(), path.toStdString());
        return true;
    }

    QString format;
    if (suffix == QStringLiteral("png")) format = QStringLiteral("png");
    else if (suffix == QStringLiteral("bmp")) format = QStringLiteral("bmp");
    else if (suffix == QStringLiteral("jpg") || suffix == QStringLiteral("jpeg"))
        format = QStringLiteral("jpeg");
    else {
        if (error) *error = QCoreApplication::translate("CtStudio", "Unsupported image extension: %1").arg(suffix);
        return false;
    }

    QImage image;
    if (content == ImageSaveContent::SourcePixels) {
        image = document_->workingBuffer().toQImage();
    } else {
        image = resolveCurrentDisplayedImage();
    }
    if (image.isNull()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Image data is empty");
        return false;
    }
    if (format == QStringLiteral("jpeg") || format == QStringLiteral("bmp")) {
        if (image.format() == QImage::Format_Grayscale16) {
            image = normalize16To8Bit(image);
            if (image.isNull()) {
                if (error) *error = QCoreApplication::translate("CtStudio", "Image conversion failed");
                return false;
            }
        }
        if (image.format() == QImage::Format_Grayscale8 || image.hasAlphaChannel()) {
            image = image.convertToFormat(QImage::Format_RGB888);
        }
    }

    if (!QDir().mkpath(target.absolutePath())) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Failed to create directory: %1").arg(target.absolutePath());
        return false;
    }
    QSaveFile outFile(path);
    if (!outFile.open(QIODevice::WriteOnly)) {
        if (error) *error = outFile.errorString();
        return false;
    }
    QImageWriter writer(&outFile, format.toLatin1());
    if (!writer.write(image)) {
        outFile.cancelWriting();
        if (error) *error = writer.errorString();
        return false;
    }
    if (!outFile.commit()) {
        if (error) *error = outFile.errorString();
        return false;
    }
    ct::logging::info("image", "导出图像 window={} path={} content={}",
                      id_.toStdString(), path.toStdString(),
                      content == ImageSaveContent::SourcePixels ? "source-lossy" : "display");
    return true;
}

bool ImageWindow::saveImageAs(QString *error) {
    if (error) error->clear();
    if (!canvas_ || !canvas_->hasImage()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "No image to save");
        return false;
    }
    ImageSaveDialog dialog(suggestedSavePath(), originalSourcePath(), this);
    while (dialog.exec() == QDialog::Accepted) {
        QString saveError;
        if (saveImageToPath(dialog.selectedPath(), dialog.contentMode(), &saveError)) {
            AppSettings::instance().setExportDirectory(
                QFileInfo(dialog.selectedPath()).absolutePath());
            AppSettings::instance().save();
            return true;
        }
        if (error) *error = saveError;
        QMessageBox::warning(this, QCoreApplication::translate("CtStudio", "Save Image"), saveError);
    }
    return false;
}

} // namespace ct
