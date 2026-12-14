#include "ui/components/ImageCanvas.h"
#include "ui/components/ImageCanvasInternal.h"
#include "ui/viewport/OpenGLImageViewport.h"
#include "AppSettings.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QCoreApplication>
#include <QImageReader>
#include <QMetaEnum>
#include <QPointer>
#include <QResizeEvent>
#include <QVBoxLayout>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace ct {

ImageCanvas::ImageCanvas(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("ImageCanvas"));
    setMinimumSize(240, 180);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAutoFillBackground(false);
    state_.center = 32768.0;
    state_.width = 65536.0;

    ownedFallbackDoc_ = std::make_unique<imaging::ImageDocument>();
    // Load persisted metrology defaults (mm/px & edge detector options) into fallback doc
    const auto &s = AppSettings::instance();
    ownedFallbackDoc_->setPixelSpacingDirect(s.defaultPixelSpacingMm());
    proc::EdgeDetectOptions eo{};
    eo.enabled = s.edgeDetectEnabled();
    eo.mode = static_cast<proc::EdgeDetectorMode>(s.edgeDetectMode());
    eo.bandWidthPx = s.edgeDetectBandWidth();
    eo.smoothSigma = s.edgeDetectSmoothSigma();
    eo.gradientThresholdRatio = s.edgeDetectThresholdRatio();
    eo.polarity = static_cast<proc::EdgePolarity>(s.edgeDetectPolarity());
    ownedFallbackDoc_->setEdgeDetectOptionsDirect(eo);
    crosshair_.enabled = s.crosshairEnabledByDefault();
    reloadAppearanceFromSettings();

    auto *vpLayout = new QVBoxLayout(this);
    vpLayout->setContentsMargins(0, 0, 0, 0);
    vpLayout->setSpacing(0);
    installRenderer(false);
}

ImageCanvas::~ImageCanvas() = default;

void ImageCanvas::installRenderer(bool forceSoftware) {
    if (renderer_ && renderer_->surfaceWidget()) {
        if (layout()) layout()->removeWidget(renderer_->surfaceWidget());
        delete renderer_.release();
    }
    renderer_ = ui::createViewportRenderer(this, forceSoftware);
    if (auto *surf = renderer_->surfaceWidget()) {
        if (layout()) layout()->addWidget(surf);
    }
    renderer_->setOverlayPainter([this](QPainter &painter, const QSize &sz) {
        paintOverlays(painter, sz);
    });
    if (auto *gl = dynamic_cast<ui::OpenGLImageViewport *>(renderer_.get())) {
        QPointer<ImageCanvas> selfGuard(this);
        connect(gl, &ui::OpenGLImageViewport::backendUnavailable, this,
                [selfGuard](const QString &) {
                    if (selfGuard) selfGuard->forceSoftwareBackendForCurrentCanvas();
                });
    }
    syncRendererState(true);
}

ui::ViewportBackendKind ImageCanvas::activeBackendKind() const noexcept {
    return renderer_ ? renderer_->backendKind() : ui::ViewportBackendKind::Software;
}

bool ImageCanvas::isHardwareAccelerated() const noexcept {
    return renderer_ && renderer_->isHardwareAccelerated();
}

void ImageCanvas::setPseudocolorLut(ui::PseudocolorLut lut) {
    if (pseudocolorLut_ == lut) return;
    pseudocolorLut_ = lut;
    requestViewportRepaint(false, false);
}

void ImageCanvas::setHighlightSaturation(bool enabled) {
    if (highlightSaturation_ == enabled) return;
    highlightSaturation_ = enabled;
    requestViewportRepaint(false, false);
}

QImage ImageCanvas::captureRenderedViewport() {
    if (!renderer_) return {};
    syncRendererState(false);
    return renderer_->captureRenderedFrame();
}

void ImageCanvas::forceSoftwareBackendForCurrentCanvas() {
    if (renderer_ && renderer_->backendKind() == ui::ViewportBackendKind::Software) return;
    installRenderer(true);
    if ((display_.isNull() || displayDirty_) && hasImage()) {
        rebuildDisplay();
    }
    requestViewportRepaint(true);
}

void ImageCanvas::syncRendererState(bool bufferChanged) {
    if (!renderer_) return;
    const auto buf = activeBuffer();
    if (bufferChanged) {
        renderer_->setSourceBuffer(buf);
    }
    ui::ViewportRenderParams rp;
    rp.targetRect = targetRect();
    rp.viewportSize = size();
    rp.canvasBackground = theme::visualPalette().canvas;
    rp.center = state_.center;
    rp.width = state_.width;
    rp.gamma = state_.gamma;
    rp.invert = state_.invert;
    rp.smoothFiltering = (state_.zoom < 4.0);
    rp.pseudocolor = pseudocolorLut_;
    rp.highlightSaturation = highlightSaturation_;
    rp.highlightLow = 0.0;
    rp.highlightHigh = maximumValue();
    rp.defectOverlayRgba = defectOverlayRgba_;
    rp.showDefectOverlay = showDefectOverlay_;
    rp.overlayRevision = overlayRevision_;
    if (!renderer_->isHardwareAccelerated()) {
        if ((display_.isNull() || displayDirty_) && hasImage()) {
            rebuildDisplay();
        }
        rp.softwareDisplayImage = display_;
    }
    renderer_->setRenderParams(rp);
}

void ImageCanvas::invalidateOverlay() {
    requestViewportRepaint(false, true);
}

void ImageCanvas::requestViewportRepaint(bool bufferChanged, bool overlayChanged) {
    if (overlayChanged) {
        ++overlayRevision_;
    }
    syncRendererState(bufferChanged);
    if (renderer_) {
        renderer_->requestRepaint();
    } else {
        QWidget::update();
    }
}

QImage ImageCanvas::displayImage() const {
    if ((display_.isNull() || displayDirty_) && hasImage()) {
        const_cast<ImageCanvas *>(this)->rebuildDisplay();
    }
    return display_;
}

void ImageCanvas::bindDocument(imaging::ImageDocument *document) {
    document_ = document;
    if (document_) {
        ownedFallbackDoc_.reset();
    } else if (!ownedFallbackDoc_) {
        ownedFallbackDoc_ = std::make_unique<imaging::ImageDocument>();
    }
}

void ImageCanvas::applyStatsToFrameStats(const imaging::CachedBufferStats &cached) {
    stats_ = FrameStats{};
    if (!cached.valid) return;
    stats_.valid = true;
    stats_.minVal = cached.minVal;
    stats_.maxVal = cached.maxVal;
    stats_.meanVal = cached.meanVal;
    stats_.stdDev = cached.stdDev;
    stats_.saturatedRatio = cached.saturatedRatio;
    stats_.histogram = cached.hist64;
}

void ImageCanvas::syncFromDocument(bool resetView, const io::LoadedCtImage *viewPreset) {
    filterPreviewBuffer_ = {};
    showingRawComparison_ = false;
    draft_.reset();
    selectedMeasurementId_ = 0;
    draggingHandle_ = false;
    displayedBufferId_ = 0;
    ++displayMappingVersion_;
    displayedMappingVersion_ = 0;

    if (!hasImage()) {
        display_ = QImage();
        displayDirty_ = true;
        stats_ = FrameStats{};
        fitPending_ = false;
        requestViewportRepaint(true);
        if (onViewportChanged) onViewportChanged();
        return;
    }

    if (resetView) {
        fitPending_ = true;
        resetWindowToImage();
        if (viewPreset) {
            if (const auto &d = viewPreset->native; d && d->finite) {
                const auto lo = d->counts.isNull() ? 0. : d->low;
                const auto hi = d->counts.isNull() ? (d->high > d->low ? 65535. : 0.) : d->high;
                state_.center = (lo + hi) / 2;
                state_.width = hi - lo + 1;
            }
            if (viewPreset->hasWindowPreset && viewPreset->windowWidth > 0.0) {
                const auto d = viewPreset->native;
                state_.center = std::clamp(d ? (viewPreset->windowCenter - d->offset()) / d->scale()
                                             : viewPreset->windowCenter,
                                           0.0, maximumValue());
                state_.width = detail::canvas::clampWindowWidth(
                    viewPreset->windowWidth / (d ? d->scale() : 1.), maximumValue());
            }
            if (viewPreset->hasGammaInvert) {
                state_.gamma = std::clamp(viewPreset->gamma, 0.05, 10.0);
                state_.invert = viewPreset->invert;
            }
        }
    }
    recomputeStats();
    if (!isHardwareAccelerated()) {
        rebuildDisplay();
    } else {
        displayDirty_ = true;
        displayedMappingVersion_ = 0;
    }
    syncRendererState(true);
    if (resetView && width() > 16 && height() > 16) {
        fitToWindow();
    } else {
        clampPan();
    }
    requestViewportRepaint(true);
}

void ImageCanvas::refreshPresentationFromDocument(bool pixelsChanged) {
    if (pixelsChanged && !filterPreviewBuffer_.isNull()) {
        filterPreviewBuffer_ = {};
        ++displayMappingVersion_;
    }
    if (!hasImage()) {
        display_ = QImage();
        displayDirty_ = true;
        stats_ = FrameStats{};
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        showingRawComparison_ = false;
        requestViewportRepaint(true);
        return;
    }
    if (!hasProcessedImage()) {
        showingRawComparison_ = false;
    }
    if (pixelsChanged || display_.isNull() || displayedBufferId_ != activeBuffer().bufferId()) {
        const auto &buf = activeBuffer();
        const std::uint64_t pixels =
            static_cast<std::uint64_t>(buf.width()) * static_cast<std::uint64_t>(buf.height());
        if (onPresentationPreparationRequested && pixels >= 262144ULL) {
            onPresentationPreparationRequested(true);
            clampPan();
        } else {
            recomputeStats();
            if (!isHardwareAccelerated()) {
                rebuildDisplay();
            } else {
                displayDirty_ = true;
                displayedMappingVersion_ = 0;
            }
            clampPan();
        }
    }
    requestViewportRepaint(true);
    notifyStateChanged();
}

void ImageCanvas::setFilterPreviewBuffer(imaging::ImageBuffer buffer) {
    if (filterPreviewBuffer_.isNull() && buffer.isNull()) return;
    filterPreviewBuffer_ = std::move(buffer);
    ++displayMappingVersion_;
    refreshPresentationFromDocument(false);
}

void ImageCanvas::presentPreparedDisplay(const QImage &display,
                                         const imaging::CachedBufferStats &stats,
                                         bool wasEmptyBeforePresent,
                                         bool sizeChanged,
                                         std::uint64_t mappingVersion) {
    if (!hasImage()) {
        display_ = QImage();
        displayDirty_ = true;
        stats_ = FrameStats{};
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        requestViewportRepaint(true);
        return;
    }
    if (!hasProcessedImage()) {
        showingRawComparison_ = false;
    }
    if (stats.valid) {
        document()->injectCachedStats(stats);
        applyStatsToFrameStats(stats);
    }
    if (!display.isNull()) {
        if (mappingVersion == 0 || mappingVersion == displayMappingVersion_) {
            display_ = display;
            displayDirty_ = false;
            displayedBufferId_ = activeBuffer().bufferId();
            displayedMappingVersion_ = (mappingVersion != 0) ? mappingVersion : displayMappingVersion_;
        }
    } else {
        rebuildDisplay();
    }
    if (wasEmptyBeforePresent) {
        autoWindowLevel();
        if (width() > 16 && height() > 16) {
            fitToWindow();
        } else {
            fitPending_ = true;
        }
    } else {
        if (sizeChanged) clampPan();
        requestViewportRepaint(true);
    }
}

void ImageCanvas::syncWindowStateWithoutRebuild(double center, double width,
                                                double gamma, bool invert) {
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = detail::canvas::clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    ++displayMappingVersion_;
}

void ImageCanvas::setPreparedDisplayOnly(const QImage &display, std::uint64_t bufferId,
                                         std::uint64_t mappingVersion) {
    if (display.isNull() || activeBuffer().bufferId() != bufferId) return;
    if (mappingVersion != 0 && mappingVersion != displayMappingVersion_) return;
    display_ = display;
    displayDirty_ = false;
    displayedBufferId_ = bufferId;
    displayedMappingVersion_ = (mappingVersion != 0) ? mappingVersion : displayMappingVersion_;
    requestViewportRepaint(true);
}

void ImageCanvas::injectPreparedStats(const imaging::CachedBufferStats &stats) {
    if (!stats.valid || !hasImage()) return;
    if (stats.bufferId != activeBuffer().bufferId()) return;
    document()->injectCachedStats(stats);
    applyStatsToFrameStats(stats);
    requestViewportRepaint(true);
}

bool ImageCanvas::loadImage(const QString &path, QString *error) {
    io::LoadedCtImage loaded;
    if (!io::loadCtImageFile(path, &loaded, error)) {
        return false;
    }
    applyLoadedCtImage(loaded, path);
    return true;
}

bool ImageCanvas::loadRawImage(const QString &path, const io::RawImportOptions &opts,
                               QString *error) {
    io::LoadedCtImage loaded;
    if (!io::loadRawBinaryImage(path, opts, &loaded, error)) {
        return false;
    }
    applyLoadedCtImage(loaded, path);
    return true;
}

void ImageCanvas::applyLoadedCtImage(const io::LoadedCtImage &loaded,
                                     const QString &path) {
    io::LoadedCtImage normalized = loaded;
    const auto fmt = loaded.image.format();
    if (fmt != QImage::Format_Grayscale16 && fmt != QImage::Format_Grayscale8 && !loaded.image.isNull()) {
        if (normalized.formatDescription.isEmpty() ||
            normalized.formatDescription == QStringLiteral("Mono8") ||
            normalized.formatDescription == QStringLiteral("Mono16")) {
            const char *rawName = QMetaEnum::fromType<QImage::Format>().valueToKey(fmt);
            QString sourceName = rawName ? QString::fromLatin1(rawName)
                                       : QCoreApplication::translate("CtStudio", "Source format");
            sourceName.remove(QStringLiteral("Format_"));
            normalized.formatDescription = QCoreApplication::translate("CtStudio", "Mono8 (converted from %1)").arg(sourceName);
        }
    }
    document()->loadFromLoadedImage(normalized,
                                    path.isEmpty() ? imaging::DocumentSourceKind::Memory
                                                   : imaging::DocumentSourceKind::File,
                                    path, QString(), -1,
                                    AppSettings::instance().defaultPixelSpacingMm());
    syncFromDocument(true, &loaded);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setImage(const QImage &image) {
    if (image.isNull()) {
        clear();
        return;
    }
    QString desc;
    const auto fmt = image.format();
    if (fmt == QImage::Format_Grayscale16) {
        desc = QStringLiteral("Mono16");
    } else if (fmt == QImage::Format_Grayscale8) {
        desc = QStringLiteral("Mono8");
    } else {
        const char *rawName = QMetaEnum::fromType<QImage::Format>().valueToKey(fmt);
        QString sourceName = rawName ? QString::fromLatin1(rawName)
                                   : QCoreApplication::translate("CtStudio", "Source format");
        sourceName.remove(QStringLiteral("Format_"));
        desc = QCoreApplication::translate("CtStudio", "Mono8 (converted from %1)").arg(sourceName);
    }
    auto buf = imaging::ImageBuffer::fromQImage(image);
    document()->loadFromMemoryBuffer(std::move(buf), QString(), desc, QString(), true);
    syncFromDocument(true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::updateLiveMono16Frame(int w, int h,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &formatLabel) {
    if (w <= 0 || h <= 0 || !pixels) return;
    const bool wasEmpty = !hasImage();
    const QSize prevSize = imageSize();

    const cv::Mat rawView(h, w, CV_16UC1, const_cast<std::uint16_t *>(pixels));
    auto buf = imaging::ImageBuffer::fromCvMatCopy(
        rawView, std::clamp(validBits, 8, 16),
        imaging::IntensitySemantics::RawDetectorCounts);
    imaging::LiveFrameBundle bundle;
    bundle.rawBuffer = buf;
    bundle.processedBuffer = buf;
    bundle.hasProcessed = false;
    bundle.formatDescription = formatLabel;
    showingRawComparison_ = false;
    document()->presentLiveFrameBundle(std::move(bundle));

    const bool sizeChanged = (prevSize != imageSize());
    recomputeStats();
    if (wasEmpty) {
        autoWindowLevel();
        if (width() > 16 && height() > 16) {
            fitToWindow();
        } else {
            fitPending_ = true;
        }
    } else {
        rebuildDisplay();
        if (sizeChanged) clampPan();
        requestViewportRepaint(true);
    }
}

void ImageCanvas::applyProcessedImage(const QImage &processed,
                                      const QString &filterLabel) {
    if (processed.isNull()) return;
    restoreWorkingImageDirect(processed, filterLabel, true);
}

void ImageCanvas::restoreWorkingImageDirect(const QImage &working,
                                            const QString &filterLabel,
                                            bool isProcessed) {
    if (working.isNull()) return;
    auto buf = imaging::ImageBuffer::fromQImage(working, document()->validBits(),
                                                imaging::IntensitySemantics::NormalizedLinear);
    showingRawComparison_ = false;
    document()->restoreWorkingBufferDirect(std::move(buf), filterLabel, isProcessed);
    recomputeStats();
    rebuildDisplay();
    requestViewportRepaint(true);
    notifyStateChanged();
}

void ImageCanvas::setCompareRaw(bool showRaw) {
    if (!hasProcessedImage() || document()->rawBuffer().isNull()) {
        showingRawComparison_ = false;
        return;
    }
    if (showingRawComparison_ == showRaw) return;
    showingRawComparison_ = showRaw;
    ++displayMappingVersion_;
    const auto &buf = activeBuffer();
    const std::uint64_t pixels =
        static_cast<std::uint64_t>(buf.width()) * static_cast<std::uint64_t>(buf.height());
    if (onPresentationPreparationRequested && pixels >= 262144ULL) {
        onPresentationPreparationRequested(true);
    } else {
        recomputeStats();
        rebuildDisplay();
    }
    requestViewportRepaint(true);
    notifyStateChanged();
}

void ImageCanvas::clear() {
    document()->clear();
    display_ = QImage();
    displayDirty_ = true;
    displayedBufferId_ = 0;
    ++displayMappingVersion_;
    displayedMappingVersion_ = 0;
    stats_ = FrameStats{};
    showingRawComparison_ = false;
    fitPending_ = false;
    panning_ = false;
    windowing_ = false;
    state_ = ViewState{};
    draft_.reset();
    selectedMeasurementId_ = 0;
    draggingHandle_ = false;
    requestViewportRepaint(true);
    if (onViewportChanged) onViewportChanged();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setToolMode(ToolMode mode) {
    if (toolMode_ == mode) return;
    draft_.reset();
    draggingHandle_ = false;
    toolMode_ = mode;
    updateCursorForMode();
    requestViewportRepaint(false, true);
    if (onToolModeChanged) onToolModeChanged(toolMode_);
}

void ImageCanvas::cancelActiveDraft() {
    if (!draft_.has_value()) return;
    draft_.reset();
    requestViewportRepaint(false, true);
}

void ImageCanvas::setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts) {
    document()->setEdgeDetectOptionsDirect(opts);
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setPixelSpacingMmDirect(double mmPerPx) {
    document()->setPixelSpacingDirect(mmPerPx);
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setSelectedMeasurementId(std::uint64_t id) {
    if (selectedMeasurementId_ == id) return;
    selectedMeasurementId_ = id;
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::addMeasurementDirect(proc::MeasurementItem item) {
    if (item.id == 0) item.id = allocateMeasurementId();
    selectedMeasurementId_ = item.id;
    document()->addMeasurementDirect(std::move(item));
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::replaceMeasurementDirect(const proc::MeasurementItem &item) {
    document()->replaceMeasurementDirect(item);
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::removeMeasurementDirect(std::uint64_t id) {
    document()->removeMeasurementDirect(id);
    if (selectedMeasurementId_ == id) selectedMeasurementId_ = 0;
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setMeasurementsDirect(std::vector<proc::MeasurementItem> items) {
    document()->setMeasurementsDirect(std::move(items));
    if (selectedMeasurementId_ != 0 && !document()->findMeasurementMutable(selectedMeasurementId_)) {
        selectedMeasurementId_ = 0;
    }
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::recomputeAllMeasurements() {
    document()->recomputeMeasurementsSync();
    invalidateOverlay();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setCnrReferenceMeasurementId(std::uint64_t id) {
    if (document()->cnrReferenceId() == id) return;
    document()->setCnrReferenceId(id);
    requestViewportRepaint(false, true);
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setDefectOverlayMask(const QImage &mask8U, bool visible) {
    showDefectOverlay_ = visible;
    defectOverlayMask_ = mask8U;
    defectOverlayRgba_ = QImage();
    if (visible && !mask8U.isNull()) {
        QImage g = (mask8U.format() == QImage::Format_Grayscale8)
                       ? mask8U
                       : mask8U.convertToFormat(QImage::Format_Grayscale8);
        QImage rgba(g.size(), QImage::Format_ARGB32_Premultiplied);
        rgba.fill(Qt::transparent);
        const auto &s = AppSettings::instance();
        QColor dc(s.defectOverlayColor());
        if (!dc.isValid()) dc = QColor(239, 68, 68);
        const int alpha = qRound(s.defectOverlayOpacity() * 2.55);
        const QRgb redPx = qPremultiply(qRgba(dc.red(), dc.green(), dc.blue(), alpha));
        for (int y = 0; y < g.height(); ++y) {
            const auto *srcRow = g.constScanLine(y);
            auto *dstRow = reinterpret_cast<QRgb *>(rgba.scanLine(y));
            for (int x = 0; x < g.width(); ++x) {
                if (srcRow[x] > 0) dstRow[x] = redPx;
            }
        }
        defectOverlayRgba_ = std::move(rgba);
    }
    requestViewportRepaint(true);
}

void ImageCanvas::updateCursorForMode() {
    if (toolMode_ == ToolMode::Pan) {
        unsetCursor();
    } else {
        setCursor(Qt::CrossCursor);
    }
}

void ImageCanvas::recomputeStats() {
    stats_ = FrameStats{};
    const auto &buf = activeBuffer();
    if (buf.isNull()) return;
    applyStatsToFrameStats(document()->statsForBuffer(buf));
}

void ImageCanvas::autoWindowLevel(double lowPct, double highPct) {
    const auto &buf = activeBuffer();
    if (buf.isNull()) return;
    if (!stats_.valid) recomputeStats();
    const double lp = std::clamp(lowPct, 0.0, 0.45);
    const double hp = std::clamp(highPct, lp + 0.01, 1.0);
    if (lp <= 1e-6 && hp >= 1.0 - 1e-6) {
        autoWindowLevelMinMax();
        return;
    }

    if (auto d = buf.native; d && d->counts.isNull() && d->finite) {
        std::vector<double> values;
        values.reserve(size_t(d->finite));
        for (int y = 0; y < d->height; ++y)
            for (int x = 0; x < d->width; ++x) {
                const double v = d->value(x, y);
                if (std::isfinite(v))
                    values.push_back(v);
            }
        auto pct = [&](double q) {
            auto it = values.begin() + size_t((values.size() - 1) * q);
            std::nth_element(values.begin(), it, values.end());
            return (*it - d->offset()) / d->scale();
        };
        const double lo = pct(lp), hi = pct(hp);
        applyWindowLevel((lo + hi) * .5, hi - lo + 1, state_.gamma, state_.invert);
        return;
    }
    const bool is16 = (buf.format() != imaging::PixelFormat::Gray8);
    const int nBins = is16 ? 65536 : 256;
    std::vector<std::uint64_t> hist(static_cast<std::size_t>(nBins), 0);
    const int w = buf.width();
    const int h = buf.height();
    const std::uint64_t total = static_cast<std::uint64_t>(w) * static_cast<std::uint64_t>(h);
    if (total == 0) return;

    for (int y = 0; y < h; ++y) {
        const auto *row = buf.constRowPtr(y);
        if (buf.format() == imaging::PixelFormat::Gray16) {
            const auto *p16 = reinterpret_cast<const std::uint16_t *>(row);
            for (int x = 0; x < w; ++x) ++hist[p16[x]];
        } else if (buf.format() == imaging::PixelFormat::Gray8) {
            for (int x = 0; x < w; ++x) ++hist[row[x]];
        } else {
            const auto *pf = reinterpret_cast<const float *>(row);
            for (int x = 0; x < w; ++x) {
                const int b = std::clamp(static_cast<int>(std::lround(pf[x])), 0, 65535);
                ++hist[static_cast<std::size_t>(b)];
            }
        }
    }

    auto findQuantile = [&](double q) -> double {
        const std::uint64_t target = static_cast<std::uint64_t>(q * static_cast<double>(total - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < nBins; ++i) {
            acc += hist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(nBins - 1);
    };

    const double lo = findQuantile(lp);
    const double hi = findQuantile(hp);
    const double span = std::max(16.0, hi - lo);
    applyWindowLevel(lo + span * 0.5, span, state_.gamma, state_.invert);
}

void ImageCanvas::autoWindowLevelMinMax() {
    if (!hasImage()) return;
    if (auto d = activeBuffer().native; d && d->finite) {
        const auto lo = (d->low - d->offset()) / d->scale(), hi = (d->high - d->offset()) / d->scale();
        applyWindowLevel((lo + hi) / 2, hi - lo + 1, state_.gamma, state_.invert);
        return;
    }
    if (!stats_.valid) recomputeStats();
    const double span = std::max(16.0, stats_.maxVal - stats_.minVal);
    applyWindowLevel(stats_.minVal + span * 0.5, span, state_.gamma, state_.invert);
}

bool ImageCanvas::autoWindowLevelFromSelectedRoi(double lowPct, double highPct) {
    const auto &buf = activeBuffer();
    if (buf.isNull()) return false;
    const proc::MeasurementItem *roi = nullptr;
    for (const auto &m : measurements()) {
        if (m.id == selectedMeasurementId_ &&
            (m.kind == proc::MeasurementKind::Circle ||
             m.kind == proc::MeasurementKind::Ellipse ||
             m.kind == proc::MeasurementKind::Rectangle ||
             m.kind == proc::MeasurementKind::Polygon)) {
            roi = &m;
            break;
        }
    }
    if (!roi) return false;

    const cv::Mat mat = buf.readOnlyMatView();
    const cv::Mat mask = proc::buildMeasurementMask(*roi, mat.size());
    if (mask.empty() || cv::countNonZero(mask) <= 0) return false;

    if (mat.depth() == CV_32F) {
        std::vector<double> vals;
        for (int y = 0; y < mat.rows; ++y) {
            const auto *mRow = mask.ptr<std::uint8_t>(y);
            const auto *sRow = mat.ptr<float>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow[x] && std::isfinite(sRow[x])) {
                    vals.push_back(static_cast<double>(sRow[x]));
                }
            }
        }
        if (vals.empty()) return false;
        std::sort(vals.begin(), vals.end());
        const std::size_t n = vals.size();
        const double lo = vals[static_cast<std::size_t>(std::clamp(lowPct, 0.0, 1.0) * static_cast<double>(n - 1))];
        const double hi = vals[static_cast<std::size_t>(std::clamp(highPct, 0.0, 1.0) * static_cast<double>(n - 1))];
        const double span = std::max(16.0, hi - lo);
        applyWindowLevel(lo + span * 0.5, span, state_.gamma, state_.invert);
        return true;
    }

    const int nBins = (mat.depth() == CV_16U) ? 65536 : 256;
    std::vector<std::uint64_t> hist(static_cast<std::size_t>(nBins), 0);
    std::uint64_t total = 0;
    for (int y = 0; y < mat.rows; ++y) {
        const auto *mRow = mask.ptr<std::uint8_t>(y);
        if (mat.depth() == CV_16U) {
            const auto *sRow = mat.ptr<std::uint16_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow[x]) { ++hist[sRow[x]]; ++total; }
            }
        } else {
            const auto *sRow = mat.ptr<std::uint8_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow[x]) { ++hist[sRow[x]]; ++total; }
            }
        }
    }
    if (total == 0) return false;
    auto findQ = [&](double q) -> double {
        const std::uint64_t target = static_cast<std::uint64_t>(std::clamp(q, 0.0, 1.0) * static_cast<double>(total - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < nBins; ++i) {
            acc += hist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(nBins - 1);
    };
    const double lo = findQ(lowPct);
    const double hi = findQ(highPct);
    const double span = std::max(16.0, hi - lo);
    applyWindowLevel(lo + span * 0.5, span, state_.gamma, state_.invert);
    return true;
}

ImageCanvas::DetailedHistogram ImageCanvas::computeDetailedHistogram(int numBins, bool selectedRoiOnly) {
    DetailedHistogram out;
    const auto &buf = activeBuffer();
    if (buf.isNull()) return out;
    const int bins = std::clamp(numBins, 32, 1024);

    // Fast path: reuse cached per-buffer 256-bin stats for full-image requests!
    if (!selectedRoiOnly && bins == 256) {
        const auto cached = document()->statsForBuffer(buf);
        if (cached.valid && static_cast<int>(cached.hist256.size()) == 256) {
            out.valid = true;
            out.usingRoi = false;
            out.scopeLabel = QCoreApplication::translate("CtStudio", "Full Image (%1×%2)").arg(buf.width()).arg(buf.height());
            out.rangeMax = cached.rangeMax;
            out.minVal = cached.minVal;
            out.maxVal = cached.maxVal;
            out.meanVal = cached.meanVal;
            out.stdDev = cached.stdDev;
            out.medianVal = cached.medianVal;
            out.p05Val = cached.p05Val;
            out.p95Val = cached.p95Val;
            out.saturatedRatio = cached.saturatedRatio;
            out.bins = cached.hist256;
            return out;
        }
    }

    out.bins.assign(static_cast<std::size_t>(bins), 0u);
    out.rangeMax = maximumValue();

    const cv::Mat mat = buf.readOnlyMatView();
    cv::Mat mask;
    if (selectedRoiOnly) {
        for (const auto &m : measurements()) {
            if (m.id == selectedMeasurementId_) {
                mask = proc::buildMeasurementMask(m, mat.size());
                if (!mask.empty() && cv::countNonZero(mask) > 0) {
                    out.usingRoi = true;
                    out.scopeLabel = QStringLiteral("ROI #%1 (%2)").arg(m.id).arg(proc::measurementKindName(m.kind));
                }
                break;
            }
        }
    }
    if (!out.usingRoi) {
        out.scopeLabel = QCoreApplication::translate("CtStudio", "Full Image (%1×%2)").arg(mat.cols).arg(mat.rows);
    }

    if (mat.depth() == CV_32F) {
        std::vector<double> vals;
        double sumF = 0.0;
        double sumSqF = 0.0;
        std::uint64_t satCountF = 0;
        const double satThreshF = out.rangeMax * 0.995;
        const double invRange = 1.0 / std::max(1.0, out.rangeMax);
        for (int y = 0; y < mat.rows; ++y) {
            const auto *mRow = out.usingRoi ? mask.ptr<std::uint8_t>(y) : nullptr;
            const auto *sRow = mat.ptr<float>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const float fv = sRow[x];
                if (!std::isfinite(fv)) continue;
                const double dv = static_cast<double>(fv);
                vals.push_back(dv);
                sumF += dv;
                sumSqF += dv * dv;
                if (dv >= satThreshF) ++satCountF;
                const double norm = std::clamp(dv * invRange, 0.0, 1.0);
                const int b = std::clamp(static_cast<int>(norm * (bins - 1)), 0, bins - 1);
                ++out.bins[static_cast<std::size_t>(b)];
            }
        }
        if (vals.empty()) return out;
        std::sort(vals.begin(), vals.end());
        const std::size_t n = vals.size();
        const double invN = 1.0 / static_cast<double>(n);
        out.valid = true;
        out.minVal = vals.front();
        out.maxVal = vals.back();
        out.meanVal = sumF * invN;
        out.stdDev = std::sqrt(std::max(0.0, sumSqF * invN - out.meanVal * out.meanVal));
        out.p05Val = vals[static_cast<std::size_t>(0.05 * static_cast<double>(n - 1))];
        out.medianVal = vals[n / 2];
        out.p95Val = vals[static_cast<std::size_t>(0.95 * static_cast<double>(n - 1))];
        out.saturatedRatio = static_cast<double>(satCountF) / static_cast<double>(n);
        return out;
    }

    const int fullLevels = (mat.depth() == CV_16U) ? 65536 : 256;
    std::vector<std::uint64_t> fullHist(static_cast<std::size_t>(fullLevels), 0);
    std::uint64_t total = 0;
    std::uint64_t sum = 0;
    double sumSq = 0.0;
    std::uint64_t satCount = 0;
    const double satThresh = out.rangeMax * 0.995;
    double minV = out.rangeMax;
    double maxV = 0.0;

    for (int y = 0; y < mat.rows; ++y) {
        const auto *mRow = out.usingRoi ? mask.ptr<std::uint8_t>(y) : nullptr;
        if (mat.depth() == CV_16U) {
            const auto *sRow = mat.ptr<std::uint16_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const std::uint16_t v = sRow[x];
                ++fullHist[v];
                const int b = std::min(bins - 1, static_cast<int>((static_cast<std::uint64_t>(v) * bins) / 65536ULL));
                ++out.bins[static_cast<std::size_t>(b)];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<double>(v) * static_cast<double>(v);
                if (v >= satThresh) ++satCount;
                ++total;
            }
        } else {
            const auto *sRow = mat.ptr<std::uint8_t>(y);
            for (int x = 0; x < mat.cols; ++x) {
                if (mRow && !mRow[x]) continue;
                const std::uint8_t v = sRow[x];
                ++fullHist[v];
                const int b = std::min(bins - 1, (static_cast<int>(v) * bins) / 256);
                ++out.bins[static_cast<std::size_t>(b)];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<double>(v) * static_cast<double>(v);
                if (v >= satThresh) ++satCount;
                ++total;
            }
        }
    }
    if (total == 0) return out;
    auto findQ = [&](double q) -> double {
        const std::uint64_t target = static_cast<std::uint64_t>(q * static_cast<double>(total - 1));
        std::uint64_t acc = 0;
        for (int i = 0; i < fullLevels; ++i) {
            acc += fullHist[static_cast<std::size_t>(i)];
            if (acc > target) return static_cast<double>(i);
        }
        return static_cast<double>(fullLevels - 1);
    };

    out.valid = true;
    out.minVal = minV;
    out.maxVal = maxV;
    out.meanVal = static_cast<double>(sum) / static_cast<double>(total);
    out.stdDev = std::sqrt(std::max(0.0, sumSq / static_cast<double>(total) - out.meanVal * out.meanVal));
    out.p05Val = findQ(0.05);
    out.medianVal = findQ(0.50);
    out.p95Val = findQ(0.95);
    out.saturatedRatio = static_cast<double>(satCount) / static_cast<double>(total);
    return out;
}

proc::LineProfileData ImageCanvas::extractActiveProfile(int overrideBandWidthPx) {
    const auto &buf = activeBuffer();
    if (buf.isNull()) return {};
    const auto &items = measurements();
    const proc::MeasurementItem *target = nullptr;
    if (draft_.has_value() &&
        (draft_->kind == proc::MeasurementKind::Profile || draft_->kind == proc::MeasurementKind::Line) &&
        draft_->points.size() >= 2) {
        target = &(*draft_);
    }
    if (!target && selectedMeasurementId_ != 0) {
        for (const auto &m : items) {
            if (m.id == selectedMeasurementId_ &&
                (m.kind == proc::MeasurementKind::Profile || m.kind == proc::MeasurementKind::Line) &&
                m.points.size() >= 2) {
                target = &m;
                break;
            }
        }
    }
    if (!target) {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->kind == proc::MeasurementKind::Profile && it->points.size() >= 2) {
                target = &(*it);
                break;
            }
        }
    }
    if (!target) {
        for (auto it = items.rbegin(); it != items.rend(); ++it) {
            if (it->kind == proc::MeasurementKind::Line && it->points.size() >= 2) {
                target = &(*it);
                break;
            }
        }
    }
    if (!target) return {};
    const int bw = (overrideBandWidthPx >= 1) ? overrideBandWidthPx : std::max(1, target->caliperBandWidthPx);
    return proc::extractLineProfile(buf.analysisMat(), target->points[0], target->points[1], bw,
                                    pixelSpacingMm());
}

void ImageCanvas::setHistogramOverlayVisible(bool visible) {
    if (showHistogramOverlay_ == visible) return;
    showHistogramOverlay_ = visible;
    requestViewportRepaint(true);
}

double ImageCanvas::maximumValue() const {
    return maximumRawValue();
}

void ImageCanvas::resetWindowToImage() {
    const double maximum = maximumValue();
    state_.center = maximum * 0.5;
    state_.width = maximum + 1.0;
    state_.gamma = std::clamp(AppSettings::instance().defaultGamma(), 0.05, 10.0);
    state_.invert = false;
}

void ImageCanvas::rebuildDisplay() {
    const auto &buf = activeBuffer();
    if (buf.isNull()) {
        display_ = QImage();
        displayDirty_ = true;
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        return;
    }
    const bool is16 = (buf.format() != imaging::PixelFormat::Gray8);
    if (!is16 && !state_.invert && state_.gamma == 1.0 &&
        std::abs(state_.center - 127.5) < 1e-6 &&
        std::abs(state_.width - 256.0) < 1e-6) {
        display_ = buf.toQImage();
        displayDirty_ = false;
        displayedBufferId_ = buf.bufferId();
        displayedMappingVersion_ = displayMappingVersion_;
        return;
    }
    if (display_.size() != buf.size() ||
        display_.format() != QImage::Format_Grayscale8) {
        display_ = QImage(buf.size(), QImage::Format_Grayscale8);
    }
    if (display_.isNull()) {
        return;
    }

    const int maximum = is16 ? 65535 : 255;
    const bool lutMatches =
        lutValid_ &&
        lutSixteenBit_ == is16 &&
        std::abs(lutCenter_ - state_.center) < 1e-9 &&
        std::abs(lutWidth_ - state_.width) < 1e-9 &&
        std::abs(lutGamma_ - state_.gamma) < 1e-9 &&
        lutInvert_ == state_.invert &&
        cachedLut_.size() == static_cast<std::size_t>(maximum) + 1;

    if (!lutMatches) {
        const double low = state_.center - state_.width * 0.5;
        const double inverseWidth = 1.0 / std::max(1.0, state_.width);
        const double inverseGamma = 1.0 / std::max(0.05, state_.gamma);
        const bool unitGamma = std::abs(state_.gamma - 1.0) < 1e-9;
        cachedLut_.resize(static_cast<std::size_t>(maximum) + 1);
        quint8 *lutWrite = cachedLut_.data();
        for (int value = 0; value <= maximum; ++value) {
            double mapped = (value - low) * inverseWidth;
            if (mapped <= 0.0) {
                mapped = 0.0;
            } else if (mapped >= 1.0) {
                mapped = 1.0;
            } else if (!unitGamma) {
                mapped = std::pow(mapped, inverseGamma);
            }
            if (state_.invert) {
                mapped = 1.0 - mapped;
            }
            lutWrite[value] = static_cast<quint8>(mapped * 255.0 + 0.5);
        }
        lutValid_ = true;
        lutSixteenBit_ = is16;
        lutCenter_ = state_.center;
        lutWidth_ = state_.width;
        lutGamma_ = state_.gamma;
        lutInvert_ = state_.invert;
    }

    const quint8 *lut = cachedLut_.data();
    const int w = buf.width();
    const int h = buf.height();
    for (int y = 0; y < h; ++y) {
        auto *out = display_.scanLine(y);
        const auto *inRaw = buf.constRowPtr(y);
        if (buf.format() == imaging::PixelFormat::Gray16) {
            const auto *in = reinterpret_cast<const quint16 *>(inRaw);
            for (int x = 0; x < w; ++x) out[x] = lut[in[x]];
        } else if (buf.format() == imaging::PixelFormat::Gray8) {
            for (int x = 0; x < w; ++x) out[x] = lut[inRaw[x]];
        } else {
            const auto *in = reinterpret_cast<const float *>(inRaw);
            for (int x = 0; x < w; ++x) {
                const int idx = std::clamp(static_cast<int>(std::lround(in[x])), 0, 65535);
                out[x] = lut[idx];
            }
        }
    }
    displayDirty_ = false;
    displayedBufferId_ = buf.bufferId();
    displayedMappingVersion_ = displayMappingVersion_;
}

QRectF ImageCanvas::targetRect() const {
    if (!hasImage()) return {};
    const QSize sz = imageSize();
    const double scaledWidth = sz.width() * state_.zoom;
    const double scaledHeight = sz.height() * state_.zoom;
    const QPointF centre(width() * 0.5 + state_.panX,
                         height() * 0.5 + state_.panY);
    return QRectF(centre.x() - scaledWidth * 0.5,
                  centre.y() - scaledHeight * 0.5, scaledWidth, scaledHeight);
}

void ImageCanvas::clampPan() {
    if (!hasImage()) {
        state_.panX = 0.0;
        state_.panY = 0.0;
        return;
    }
    const QSize sz = imageSize();
    const double scaledW = sz.width() * state_.zoom;
    const double scaledH = sz.height() * state_.zoom;
    const double maxPanX = scaledW > width() ? scaledW * 0.5 : 0.0;
    const double maxPanY = scaledH > height() ? scaledH * 0.5 : 0.0;
    state_.panX = std::clamp(state_.panX, -maxPanX, maxPanX);
    state_.panY = std::clamp(state_.panY, -maxPanY, maxPanY);
}

void ImageCanvas::setPan(const QPointF &pan, bool notify) {
    if (!hasImage()) return;
    state_.panX = std::isfinite(pan.x()) ? pan.x() : 0.0;
    state_.panY = std::isfinite(pan.y()) ? pan.y() : 0.0;
    fitPending_ = false;
    clampPan();
    requestViewportRepaint(true);
    if (notify) notifyStateChanged();
}

QPointF ImageCanvas::widgetToImage(const QPointF &position) const {
    if (!hasImage() || state_.zoom <= 0.0) return {};
    const QRectF target = targetRect();
    return QPointF((position.x() - target.left()) / state_.zoom,
                   (position.y() - target.top()) / state_.zoom);
}

QPointF ImageCanvas::imageToWidget(const QPointF &imgPos) const {
    if (!hasImage()) return {};
    const QRectF target = targetRect();
    return QPointF(target.left() + imgPos.x() * state_.zoom,
                   target.top() + imgPos.y() * state_.zoom);
}

void ImageCanvas::setViewState(const ViewState &state, bool notify) {
    if (!hasImage()) {
        state_ = state;
        if (notify) notifyStateChanged();
        return;
    }
    const double maximum = maximumValue();
    state_.zoom = std::clamp(
        std::isfinite(state.zoom) ? state.zoom : 1.0, detail::canvas::kMinimumZoom, detail::canvas::kMaximumZoom);
    state_.panX = std::isfinite(state.panX) ? state.panX : 0.0;
    state_.panY = std::isfinite(state.panY) ? state.panY : 0.0;
    const double newCenter = std::clamp(
        std::isfinite(state.center) ? state.center : maximum * 0.5, 0.0, maximum);
    const double newWidth = detail::canvas::clampWindowWidth(
        std::isfinite(state.width) ? state.width : maximum + 1.0, maximum);
    const double newGamma = std::clamp(
        std::isfinite(state.gamma) ? state.gamma : 1.0, 0.05, 10.0);
    const bool displayDirty = display_.isNull() ||
                              std::abs(newCenter - state_.center) > 1e-9 ||
                              std::abs(newWidth - state_.width) > 1e-9 ||
                              std::abs(newGamma - state_.gamma) > 1e-9 ||
                              state.invert != state_.invert;
    state_.center = newCenter;
    state_.width = newWidth;
    state_.gamma = newGamma;
    state_.invert = state.invert;
    fitPending_ = false;
    clampPan();
    if (displayDirty) {
        ++displayMappingVersion_;
        if (isHardwareAccelerated()) {
            displayDirty_ = true;
            displayedMappingVersion_ = 0;
            if (onDisplayMappingRequested) {
                onDisplayMappingRequested(state_);
            }
        } else if (onDisplayMappingRequested) {
            onDisplayMappingRequested(state_);
        } else {
            rebuildDisplay();
        }
    }
    requestViewportRepaint(false, true);
    if (notify) notifyStateChanged();
}

void ImageCanvas::fitToWindow() {
    if (!hasImage()) return;
    const QSize sz = imageSize();
    const double availableWidth = std::max(16, width() - 16);
    const double availableHeight = std::max(16, height() - 16);
    const double scaleX = availableWidth / sz.width();
    const double scaleY = availableHeight / sz.height();
    state_.zoom = std::clamp(std::min(scaleX, scaleY), detail::canvas::kMinimumZoom, detail::canvas::kMaximumZoom);
    state_.panX = 0.0;
    state_.panY = 0.0;
    // Before docking, Qt still reports the constructor's placeholder size.
    fitPending_ = !isVisible();
    requestViewportRepaint(true);
    notifyStateChanged();
}

void ImageCanvas::actualSize() {
    if (!hasImage()) return;
    state_.zoom = 1.0;
    state_.panX = 0.0;
    state_.panY = 0.0;
    requestViewportRepaint(true);
    notifyStateChanged();
}

void ImageCanvas::applyWindowLevel(double center, double width, double gamma,
                                   bool invert) {
    if (!hasImage()) {
        const double maximum = 65535.0;
        state_.center = std::clamp(center, 0.0, maximum);
        state_.width = detail::canvas::clampWindowWidth(width, maximum);
        state_.gamma = std::clamp(gamma, 0.05, 10.0);
        state_.invert = invert;
        notifyStateChanged();
        return;
    }
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = detail::canvas::clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    ++displayMappingVersion_;
    if (isHardwareAccelerated()) {
        displayDirty_ = true;
        displayedMappingVersion_ = 0;
        if (onDisplayMappingRequested) {
            onDisplayMappingRequested(state_);
        }
    } else if (onDisplayMappingRequested) {
        onDisplayMappingRequested(state_);
    } else {
        rebuildDisplay();
    }
    requestViewportRepaint(false, false);
    notifyStateChanged();
}

void ImageCanvas::setCrosshairEnabled(bool enabled) {
    if (crosshair_.enabled == enabled) return;
    crosshair_.enabled = enabled;
    if (enabled && hasImage() && (crosshair_.position.x() < 0.0 || crosshair_.position.y() < 0.0)) {
        const QSize sz = imageSize();
        crosshair_.position = QPointF(sz.width() * 0.5, sz.height() * 0.5);
    }
    requestViewportRepaint(false, true);
    if (onCrosshairChanged) onCrosshairChanged();
}

void ImageCanvas::setCrosshairPosition(const QPointF &imgPos) {
    QPointF clamped = imgPos;
    if (hasImage()) {
        const QSize sz = imageSize();
        clamped.setX(std::clamp(clamped.x(), 0.0, static_cast<double>(std::max(0, sz.width() - 1))));
        clamped.setY(std::clamp(clamped.y(), 0.0, static_cast<double>(std::max(0, sz.height() - 1))));
    }
    if (std::abs(crosshair_.position.x() - clamped.x()) < 1e-4 &&
        std::abs(crosshair_.position.y() - clamped.y()) < 1e-4) {
        return;
    }
    crosshair_.position = clamped;
    requestViewportRepaint(false, true);
    if (onCrosshairChanged) onCrosshairChanged();
}

void ImageCanvas::centerCrosshair() {
    if (!hasImage()) return;
    const QSize sz = imageSize();
    setCrosshairPosition(QPointF(sz.width() * 0.5, sz.height() * 0.5));
}

void ImageCanvas::setCrosshairStyle(const QColor &color, int lineWidth, Qt::PenStyle style,
                                    int opacity, int centerGap, bool showCoords) {
    if (color.isValid()) crosshair_.color = color;
    crosshair_.lineWidth = std::clamp(lineWidth, 1, 8);
    crosshair_.lineStyle = style;
    crosshair_.opacity = std::clamp(opacity, 15, 100);
    crosshair_.centerGap = std::clamp(centerGap, 0, 40);
    crosshair_.showCoords = showCoords;
    requestViewportRepaint(false, true);
    if (onCrosshairChanged) onCrosshairChanged();
}

void ImageCanvas::reloadAppearanceFromSettings() {
    const auto &s = AppSettings::instance();
    QColor cc(s.crosshairColor());
    if (!cc.isValid()) cc = QColor(QStringLiteral("#00E5A0"));
    crosshair_.color = cc;
    crosshair_.lineWidth = s.crosshairLineWidth();
    crosshair_.lineStyle = detail::canvas::penStyleFromSetting(s.crosshairLineStyle());
    crosshair_.opacity = s.crosshairOpacity();
    crosshair_.centerGap = s.crosshairCenterGap();
    crosshair_.showCoords = s.crosshairShowCoords();
    if (showDefectOverlay_ && !defectOverlayMask_.isNull()) {
        setDefectOverlayMask(defectOverlayMask_, true);
    }
    requestViewportRepaint(true);
}

void ImageCanvas::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (fitPending_ && hasImage()) {
        fitToWindow();
    } else {
        clampPan();
    }
    requestViewportRepaint(false);
    if (onViewportChanged) onViewportChanged();
}

void ImageCanvas::notifyStateChanged() {
    if (onViewStateChanged) onViewStateChanged();
}

} // namespace ct
