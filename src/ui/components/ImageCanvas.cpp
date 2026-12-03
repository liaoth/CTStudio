#include "ui/components/ImageCanvas.h"
#include "AppSettings.h"
#include "ui/theme/ThemeManager.h"
#include "io/CtImageCodec.h"
#include "processing/CvQtBridge.h"

#include <QImageReader>
#include <QKeyEvent>
#include <QMetaEnum>
#include <QMouseEvent>
#include <QPainter>
#include <QPainterPath>
#include <QResizeEvent>
#include <QWheelEvent>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <limits>
#include <vector>

namespace ct {
namespace {

constexpr double kMinimumZoom = 0.02;
constexpr double kMaximumZoom = 64.0;
constexpr double kHandleHitRadiusPx = 9.0;

double clampWindowWidth(double width, double maximum) {
    return std::clamp(width, 1.0, std::max(1.0, maximum * 4.0));
}

double pointToSegmentDistance(const QPointF &p, const QPointF &a, const QPointF &b) {
    const QPointF ab = b - a;
    const double len2 = ab.x() * ab.x() + ab.y() * ab.y();
    if (len2 < 1e-9) return std::hypot(p.x() - a.x(), p.y() - a.y());
    const double t = std::clamp(
        ((p.x() - a.x()) * ab.x() + (p.y() - a.y()) * ab.y()) / len2, 0.0, 1.0);
    const QPointF proj(a.x() + t * ab.x(), a.y() + t * ab.y());
    return std::hypot(p.x() - proj.x(), p.y() - proj.y());
}

Qt::PenStyle penStyleFromSetting(int v) {
    if (v == 0) return Qt::SolidLine;
    if (v == 2) return Qt::DashDotLine;
    return Qt::DashLine;
}

QString formatMeasurementCalloutImpl(const proc::MeasurementItem &item, double pixelSpacingMm) {
    const auto &s = AppSettings::instance();
    const int unitMode = s.measurementUnit(); // 0=Auto, 1=mm, 2=um, 3=px
    const int dec = s.measurementDecimals();
    const bool showStats = s.measurementShowStats();

    const bool hasCalibration = (pixelSpacingMm > 1e-9);
    auto fmtLen = [&](double px) -> QString {
        if (unitMode == 3 || !hasCalibration) {
            return QStringLiteral("%1 px").arg(px, 0, 'f', dec);
        }
        if (unitMode == 2) {
            return QStringLiteral("%1 µm").arg(px * pixelSpacingMm * 1000.0, 0, 'f', dec);
        }
        return QStringLiteral("%1 mm").arg(px * pixelSpacingMm, 0, 'f', dec);
    };
    auto fmtArea = [&](double px2) -> QString {
        if (unitMode == 3 || !hasCalibration) {
            return QStringLiteral("%1 px²").arg(px2, 0, 'f', dec);
        }
        if (unitMode == 2) {
            return QStringLiteral("%1 µm²").arg(px2 * pixelSpacingMm * pixelSpacingMm * 1e6, 0, 'f', dec);
        }
        return QStringLiteral("%1 mm²").arg(px2 * pixelSpacingMm * pixelSpacingMm, 0, 'f', dec);
    };

    QString out;
    switch (item.kind) {
    case proc::MeasurementKind::Line: {
        const double len = (item.autoEdgeEnabled && item.edgeDetected)
                               ? item.edgeDistancePx : item.fullLengthPx;
        out = fmtLen(len);
        if (item.autoEdgeEnabled && item.edgeDetected) out += QStringLiteral(" (寻边)");
        break;
    }
    case proc::MeasurementKind::Profile:
        out = QStringLiteral("剖面 %1").arg(fmtLen(item.fullLengthPx));
        break;
    case proc::MeasurementKind::Angle:
        out = QStringLiteral("%1°").arg(item.angleDeg, 0, 'f', dec);
        break;
    case proc::MeasurementKind::Circle:
        out = QStringLiteral("Ø %1 · A %2").arg(fmtLen(item.radiusPx * 2.0), fmtArea(item.areaPx2));
        break;
    case proc::MeasurementKind::Ellipse:
    case proc::MeasurementKind::Rectangle:
        out = QStringLiteral("%1 × %2 · A %3")
                  .arg(fmtLen(item.widthPx), fmtLen(item.heightPx), fmtArea(item.areaPx2));
        break;
    case proc::MeasurementKind::Polygon:
        out = QStringLiteral("A %1 · P %2").arg(fmtArea(item.areaPx2), fmtLen(item.perimeterPx));
        break;
    }
    if (showStats && item.roiStats.valid) {
        out += QStringLiteral(" · μ %1").arg(item.roiStats.meanVal, 0, 'f', 1);
    }
    return out;
}

void drawCalloutPill(QPainter &painter, const QPointF &anchor, const QString &text,
                     bool selected) {
    if (text.isEmpty()) return;
    const auto &s = AppSettings::instance();
    QFont font(QStringLiteral("Cascadia Mono"));
    font.setPointSizeF(static_cast<double>(s.measurementFontSize()));
    font.setWeight(QFont::Medium);
    painter.setFont(font);
    const QFontMetricsF fm(font);
    const QRectF textRect = fm.boundingRect(text);
    const qreal bw = textRect.width() + 12.0;
    const qreal bh = textRect.height() + 6.0;
    const QRect vp = painter.viewport();
    qreal bx = anchor.x() + 8.0;
    qreal by = anchor.y() - textRect.height() - 10.0;
    if (vp.width() > bw + 8.0) {
        bx = std::clamp(bx, 4.0, static_cast<qreal>(vp.width()) - bw - 4.0);
    }
    if (vp.height() > bh + 8.0) {
        by = std::clamp(by, 4.0, static_cast<qreal>(vp.height()) - bh - 4.0);
    }
    const QRectF box(bx, by, bw, bh);
    QColor bg(s.measurementLabelBgColor());
    if (!bg.isValid()) bg = QColor(24, 24, 24);
    bg.setAlpha(qRound(s.measurementLabelBgOpacity() * 2.55));
    QColor border(selected ? s.measurementSelectedColor() : s.measurementColor());
    if (!border.isValid()) border = selected ? QColor(QStringLiteral("#FFBE32")) : QColor(QStringLiteral("#3CE1FF"));
    border.setAlpha(qRound(s.measurementOpacity() * 2.55));
    QColor fg(s.measurementTextColor());
    if (!fg.isValid()) fg = QColor(QStringLiteral("#F5F7FA"));
    fg.setAlpha(qRound(s.measurementOpacity() * 2.55));

    painter.setBrush(bg);
    painter.setPen(QPen(border, 1.0));
    painter.drawRoundedRect(box, 3.0, 3.0);
    painter.setPen(fg);
    painter.drawText(box, Qt::AlignCenter, text);
}

} // namespace

QString ImageCanvas::formatMeasurementCallout(const proc::MeasurementItem &item,
                                              double pixelSpacingMm) {
    return formatMeasurementCalloutImpl(item, pixelSpacingMm);
}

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
        stats_ = FrameStats{};
        fitPending_ = false;
        update();
        if (onViewportChanged) onViewportChanged();
        return;
    }

    if (resetView) {
        fitPending_ = true;
        resetWindowToImage();
        if (viewPreset) {
            if (viewPreset->hasWindowPreset && viewPreset->windowWidth > 0.0) {
                state_.center = std::clamp(viewPreset->windowCenter, 0.0, maximumValue());
                state_.width = clampWindowWidth(viewPreset->windowWidth, maximumValue());
            }
            if (viewPreset->hasGammaInvert) {
                state_.gamma = std::clamp(viewPreset->gamma, 0.05, 10.0);
                state_.invert = viewPreset->invert;
            }
        }
    }
    recomputeStats();
    rebuildDisplay();
    if (resetView && width() > 16 && height() > 16) {
        fitToWindow();
    } else {
        clampPan();
    }
    update();
}

void ImageCanvas::refreshPresentationFromDocument(bool pixelsChanged) {
    if (pixelsChanged && !filterPreviewBuffer_.isNull()) {
        filterPreviewBuffer_ = {};
        ++displayMappingVersion_;
    }
    if (!hasImage()) {
        display_ = QImage();
        stats_ = FrameStats{};
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        showingRawComparison_ = false;
        update();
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
            rebuildDisplay();
            clampPan();
        }
    }
    update();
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
        stats_ = FrameStats{};
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        update();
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
        update();
    }
}

void ImageCanvas::syncWindowStateWithoutRebuild(double center, double width,
                                                double gamma, bool invert) {
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    ++displayMappingVersion_;
}

void ImageCanvas::setPreparedDisplayOnly(const QImage &display, std::uint64_t bufferId,
                                         std::uint64_t mappingVersion) {
    if (display.isNull() || activeBuffer().bufferId() != bufferId) return;
    if (mappingVersion != 0 && mappingVersion != displayMappingVersion_) return;
    display_ = display;
    displayedBufferId_ = bufferId;
    displayedMappingVersion_ = (mappingVersion != 0) ? mappingVersion : displayMappingVersion_;
    update();
}

void ImageCanvas::injectPreparedStats(const imaging::CachedBufferStats &stats) {
    if (!stats.valid || !hasImage()) return;
    if (stats.bufferId != activeBuffer().bufferId()) return;
    document()->injectCachedStats(stats);
    applyStatsToFrameStats(stats);
    update();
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
            QString sourceName = rawName ? QString::fromLatin1(rawName) : QStringLiteral("源格式");
            sourceName.remove(QStringLiteral("Format_"));
            normalized.formatDescription = QStringLiteral("Mono8（由 %1 转换）").arg(sourceName);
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
        QString sourceName = rawName ? QString::fromLatin1(rawName) : QStringLiteral("源格式");
        sourceName.remove(QStringLiteral("Format_"));
        desc = QStringLiteral("Mono8（由 %1 转换）").arg(sourceName);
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
        update();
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
    update();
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
    update();
    notifyStateChanged();
}

void ImageCanvas::clear() {
    document()->clear();
    display_ = QImage();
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
    update();
    if (onViewportChanged) onViewportChanged();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setToolMode(ToolMode mode) {
    if (toolMode_ == mode) return;
    draft_.reset();
    draggingHandle_ = false;
    toolMode_ = mode;
    updateCursorForMode();
    update();
    if (onToolModeChanged) onToolModeChanged(toolMode_);
}

void ImageCanvas::cancelActiveDraft() {
    if (!draft_.has_value()) return;
    draft_.reset();
    update();
}

void ImageCanvas::setEdgeDetectOptionsDirect(const proc::EdgeDetectOptions &opts) {
    document()->setEdgeDetectOptionsDirect(opts);
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setPixelSpacingMmDirect(double mmPerPx) {
    document()->setPixelSpacingDirect(mmPerPx);
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setSelectedMeasurementId(std::uint64_t id) {
    if (selectedMeasurementId_ == id) return;
    selectedMeasurementId_ = id;
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::addMeasurementDirect(proc::MeasurementItem item) {
    if (item.id == 0) item.id = allocateMeasurementId();
    selectedMeasurementId_ = item.id;
    document()->addMeasurementDirect(std::move(item));
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::replaceMeasurementDirect(const proc::MeasurementItem &item) {
    document()->replaceMeasurementDirect(item);
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::removeMeasurementDirect(std::uint64_t id) {
    document()->removeMeasurementDirect(id);
    if (selectedMeasurementId_ == id) selectedMeasurementId_ = 0;
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setMeasurementsDirect(std::vector<proc::MeasurementItem> items) {
    document()->setMeasurementsDirect(std::move(items));
    if (selectedMeasurementId_ != 0 && !document()->findMeasurementMutable(selectedMeasurementId_)) {
        selectedMeasurementId_ = 0;
    }
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::recomputeAllMeasurements() {
    document()->recomputeMeasurementsSync();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setCnrReferenceMeasurementId(std::uint64_t id) {
    if (document()->cnrReferenceId() == id) return;
    document()->setCnrReferenceId(id);
    update();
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
    update();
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
            out.scopeLabel = QStringLiteral("全图 (%1×%2)").arg(buf.width()).arg(buf.height());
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
        out.scopeLabel = QStringLiteral("全图 (%1×%2)").arg(mat.cols).arg(mat.rows);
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
    return proc::extractLineProfile(buf.readOnlyMatView(), target->points[0], target->points[1],
                                    bw, pixelSpacingMm());
}

void ImageCanvas::setHistogramOverlayVisible(bool visible) {
    if (showHistogramOverlay_ == visible) return;
    showHistogramOverlay_ = visible;
    update();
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
        displayedBufferId_ = 0;
        displayedMappingVersion_ = 0;
        return;
    }
    const bool is16 = (buf.format() != imaging::PixelFormat::Gray8);
    if (!is16 && !state_.invert && state_.gamma == 1.0 &&
        std::abs(state_.center - 127.5) < 1e-6 &&
        std::abs(state_.width - 256.0) < 1e-6) {
        display_ = buf.toQImage();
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
    update();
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
        std::isfinite(state.zoom) ? state.zoom : 1.0, kMinimumZoom, kMaximumZoom);
    state_.panX = std::isfinite(state.panX) ? state.panX : 0.0;
    state_.panY = std::isfinite(state.panY) ? state.panY : 0.0;
    const double newCenter = std::clamp(
        std::isfinite(state.center) ? state.center : maximum * 0.5, 0.0, maximum);
    const double newWidth = clampWindowWidth(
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
        if (onDisplayMappingRequested) {
            onDisplayMappingRequested(state_);
        } else {
            rebuildDisplay();
        }
    }
    update();
    if (notify) notifyStateChanged();
}

void ImageCanvas::fitToWindow() {
    if (!hasImage()) return;
    const QSize sz = imageSize();
    const double availableWidth = std::max(16, width() - 16);
    const double availableHeight = std::max(16, height() - 16);
    const double scaleX = availableWidth / sz.width();
    const double scaleY = availableHeight / sz.height();
    state_.zoom = std::clamp(std::min(scaleX, scaleY), kMinimumZoom, kMaximumZoom);
    state_.panX = 0.0;
    state_.panY = 0.0;
    fitPending_ = false;
    update();
    notifyStateChanged();
}

void ImageCanvas::actualSize() {
    if (!hasImage()) return;
    state_.zoom = 1.0;
    state_.panX = 0.0;
    state_.panY = 0.0;
    update();
    notifyStateChanged();
}

void ImageCanvas::applyWindowLevel(double center, double width, double gamma,
                                   bool invert) {
    if (!hasImage()) {
        const double maximum = 65535.0;
        state_.center = std::clamp(center, 0.0, maximum);
        state_.width = clampWindowWidth(width, maximum);
        state_.gamma = std::clamp(gamma, 0.05, 10.0);
        state_.invert = invert;
        notifyStateChanged();
        return;
    }
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    ++displayMappingVersion_;
    if (onDisplayMappingRequested) {
        onDisplayMappingRequested(state_);
    } else {
        rebuildDisplay();
    }
    update();
    notifyStateChanged();
}

void ImageCanvas::setCrosshairEnabled(bool enabled) {
    if (crosshair_.enabled == enabled) return;
    crosshair_.enabled = enabled;
    if (enabled && hasImage() && (crosshair_.position.x() < 0.0 || crosshair_.position.y() < 0.0)) {
        const QSize sz = imageSize();
        crosshair_.position = QPointF(sz.width() * 0.5, sz.height() * 0.5);
    }
    update();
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
    update();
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
    update();
    if (onCrosshairChanged) onCrosshairChanged();
}

void ImageCanvas::reloadAppearanceFromSettings() {
    const auto &s = AppSettings::instance();
    QColor cc(s.crosshairColor());
    if (!cc.isValid()) cc = QColor(QStringLiteral("#00E5A0"));
    crosshair_.color = cc;
    crosshair_.lineWidth = s.crosshairLineWidth();
    crosshair_.lineStyle = penStyleFromSetting(s.crosshairLineStyle());
    crosshair_.opacity = s.crosshairOpacity();
    crosshair_.centerGap = s.crosshairCenterGap();
    crosshair_.showCoords = s.crosshairShowCoords();
    if (showDefectOverlay_ && !defectOverlayMask_.isNull()) {
        setDefectOverlayMask(defectOverlayMask_, true);
    }
    update();
}

bool ImageCanvas::hitTestCrosshair(const QPointF &widgetPos) const {
    if (!crosshair_.enabled || !hasImage()) return false;
    const QPointF center = imageToWidget(crosshair_.position);
    return std::hypot(widgetPos.x() - center.x(), widgetPos.y() - center.y()) <= 12.0;
}

void ImageCanvas::drawCrosshair(QPainter &painter) const {
    if (!crosshair_.enabled || !hasImage()) return;
    QPointF pos = crosshair_.position;
    if (pos.x() < 0.0 || pos.y() < 0.0) {
        const QSize sz = imageSize();
        pos = QPointF(sz.width() * 0.5, sz.height() * 0.5);
    }
    const QRectF target = targetRect();
    const QPointF c = imageToWidget(pos);

    QColor col = crosshair_.color.isValid() ? crosshair_.color : QColor(QStringLiteral("#00E5A0"));
    col.setAlpha(qRound(crosshair_.opacity * 2.55));
    QPen pen(col, static_cast<qreal>(crosshair_.lineWidth), crosshair_.lineStyle);
    pen.setCosmetic(true);

    painter.save();
    painter.setClipRect(target);
    painter.setPen(pen);
    const double gap = static_cast<double>(crosshair_.centerGap);
    if (gap <= 0.5) {
        painter.drawLine(QPointF(target.left(), c.y()), QPointF(target.right(), c.y()));
        painter.drawLine(QPointF(c.x(), target.top()), QPointF(c.x(), target.bottom()));
    } else {
        painter.drawLine(QPointF(target.left(), c.y()), QPointF(c.x() - gap, c.y()));
        painter.drawLine(QPointF(c.x() + gap, c.y()), QPointF(target.right(), c.y()));
        painter.drawLine(QPointF(c.x(), target.top()), QPointF(c.x(), c.y() - gap));
        painter.drawLine(QPointF(c.x(), c.y() + gap), QPointF(c.x(), target.bottom()));
        QPen dotPen(col, 1.0, Qt::SolidLine);
        painter.setPen(dotPen);
        painter.setBrush(Qt::NoBrush);
        painter.drawEllipse(c, 2.5, 2.5);
    }
    if (crosshair_.showCoords) {
        painter.setClipping(false);
        const QString coordText = QStringLiteral("(%1, %2)")
                                      .arg(std::lround(pos.x()))
                                      .arg(std::lround(pos.y()));
        QFont cf(QStringLiteral("Cascadia Mono"));
        cf.setPointSizeF(8.5);
        painter.setFont(cf);
        const QRectF tr = QFontMetricsF(cf).boundingRect(coordText);
        const QRectF pill(c.x() + 10.0, c.y() + 10.0, tr.width() + 10.0, tr.height() + 4.0);
        painter.setBrush(QColor(16, 20, 28, 210));
        painter.setPen(QPen(col, 1.0));
        painter.drawRoundedRect(pill, 3.0, 3.0);
        painter.setPen(QColor(QStringLiteral("#F0F4F8")));
        painter.drawText(pill, Qt::AlignCenter, coordText);
    }
    painter.restore();
}

void ImageCanvas::drawSingleMeasurement(QPainter &painter,
                                        const proc::MeasurementItem &item,
                                        bool selected,
                                        bool isDraft) const {
    if (item.points.isEmpty()) return;
    const auto &s = AppSettings::instance();
    const int alpha = qRound(s.measurementOpacity() * 2.55);
    QColor baseColor(selected ? s.measurementSelectedColor() : s.measurementColor());
    if (!baseColor.isValid()) {
        baseColor = selected ? QColor(QStringLiteral("#FFBE32")) : QColor(QStringLiteral("#3CE1FF"));
    }
    if (isDraft && !selected) baseColor = baseColor.lighter(115);
    baseColor.setAlpha(alpha);
    const QColor mainColor = baseColor;
    QColor fillColor = mainColor;
    fillColor.setAlpha(std::min(alpha, 34));
    const double baseW = static_cast<double>(s.measurementLineWidth());
    QPen mainPen(mainColor, selected ? baseW + 0.6 : baseW);
    if (isDraft) mainPen.setStyle(Qt::DashLine);
    const QString calloutText = formatMeasurementCallout(item, pixelSpacingMm());

    painter.save();
    painter.setRenderHint(QPainter::Antialiasing, true);

    switch (item.kind) {
    case proc::MeasurementKind::Line: {
        if (item.points.size() < 2) break;
        const QPointF w1 = imageToWidget(item.points[0]);
        const QPointF w2 = imageToWidget(item.points[1]);
        const QPointF dv = w2 - w1;
        const double wlen = std::hypot(dv.x(), dv.y());

        // Draw caliper search corridor if auto-edge enabled
        if (item.autoEdgeEnabled && wlen > 2.0) {
            const double halfBandW =
                std::max(3.0, item.caliperBandWidthPx * 0.5 * state_.zoom);
            const QPointF n(-dv.y() / wlen * halfBandW, dv.x() / wlen * halfBandW);
            QPolygonF corridor;
            corridor << (w1 + n) << (w2 + n) << (w2 - n) << (w1 - n);
            QPen corrPen(QColor(56, 189, 248, 110), 1.0, Qt::DotLine);
            painter.setPen(corrPen);
            painter.setBrush(QColor(56, 189, 248, 16));
            painter.drawPolygon(corridor);
        }

        painter.setPen(mainPen);
        painter.drawLine(w1, w2);

        // Draw sub-pixel detected boundary ticks E1 & E2
        if (item.autoEdgeEnabled && item.edgeDetected && wlen > 2.0) {
            const QPointF e1 = imageToWidget(item.edgePoint1);
            const QPointF e2 = imageToWidget(item.edgePoint2);
            const QPointF n(-dv.y() / wlen * 9.0, dv.x() / wlen * 9.0);
            painter.setPen(QPen(QColor(QStringLiteral("#22D3EE")), 2.4));
            painter.drawLine(e1, e2);
            painter.setPen(QPen(QColor(QStringLiteral("#F59E0B")), 2.2));
            painter.drawLine(e1 - n, e1 + n);
            painter.drawLine(e2 - n, e2 + n);
            painter.setBrush(QColor(QStringLiteral("#F59E0B")));
            painter.drawEllipse(e1, 3.0, 3.0);
            painter.drawEllipse(e2, 3.0, 3.0);
        }
        drawCalloutPill(painter, (w1 + w2) * 0.5, calloutText, selected);
        break;
    }
    case proc::MeasurementKind::Profile: {
        if (item.points.size() < 2) break;
        const QPointF w1 = imageToWidget(item.points[0]);
        const QPointF w2 = imageToWidget(item.points[1]);
        const QPointF dv = w2 - w1;
        const double wlen = std::hypot(dv.x(), dv.y());
        const QColor profColor = selected ? QColor(QStringLiteral("#F59E0B"))
                                          : QColor(QStringLiteral("#10B981"));
        if (item.caliperBandWidthPx > 1 && wlen > 2.0) {
            const double halfBandW = std::max(2.0, item.caliperBandWidthPx * 0.5 * state_.zoom);
            const QPointF n(-dv.y() / wlen * halfBandW, dv.x() / wlen * halfBandW);
            QPolygonF corridor;
            corridor << (w1 + n) << (w2 + n) << (w2 - n) << (w1 - n);
            painter.setPen(QPen(QColor(16, 185, 129, 120), 1.0, Qt::DotLine));
            painter.setBrush(QColor(16, 185, 129, 20));
            painter.drawPolygon(corridor);
        }
        QPen pPen(profColor, selected ? 2.4 : 1.9, isDraft ? Qt::DashLine : Qt::SolidLine);
        painter.setPen(pPen);
        painter.drawLine(w1, w2);
        // Direction arrowhead at P2 to match 1D profile X-axis direction (P1 -> P2)
        if (wlen > 12.0) {
            const QPointF u(dv.x() / wlen, dv.y() / wlen);
            const QPointF n(-u.y(), u.x());
            const QPointF tip = w2;
            const QPointF base = w2 - u * 10.0;
            QPolygonF arrow;
            arrow << tip << (base + n * 4.5) << (base - n * 4.5);
            painter.setBrush(profColor);
            painter.drawPolygon(arrow);
        }
        drawCalloutPill(painter, (w1 + w2) * 0.5, calloutText, selected);
        break;
    }
    case proc::MeasurementKind::Angle: {
        painter.setPen(mainPen);
        const QPointF w0 = imageToWidget(item.points[0]);
        if (item.points.size() >= 2) {
            const QPointF wv = imageToWidget(item.points[1]);
            painter.drawLine(w0, wv);
            if (item.points.size() >= 3) {
                const QPointF w2 = imageToWidget(item.points[2]);
                painter.drawLine(wv, w2);
                // Draw angle arc around vertex
                const double a1 = std::atan2(-(w0.y() - wv.y()), w0.x() - wv.x()) * 180.0 / 3.14159265358979323846;
                const double a2 = std::atan2(-(w2.y() - wv.y()), w2.x() - wv.x()) * 180.0 / 3.14159265358979323846;
                double span = a2 - a1;
                while (span > 180.0) span -= 360.0;
                while (span < -180.0) span += 360.0;
                const double arcR = 24.0;
                const QRectF arcRect(wv.x() - arcR, wv.y() - arcR, arcR * 2.0, arcR * 2.0);
                painter.setPen(QPen(QColor(QStringLiteral("#22D3EE")), 1.6));
                painter.drawArc(arcRect, static_cast<int>(std::lround(a1 * 16.0)),
                                static_cast<int>(std::lround(span * 16.0)));
                drawCalloutPill(painter, wv, calloutText, selected);
            }
        }
        break;
    }
    case proc::MeasurementKind::Circle: {
        if (item.points.size() < 2) break;
        const QPointF wc = imageToWidget(item.points[0]);
        const QPointF wr = imageToWidget(item.points[1]);
        const double rW = std::hypot(wr.x() - wc.x(), wr.y() - wc.y());
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawEllipse(wc, rW, rW);
        painter.setPen(QPen(mainColor, 1.0, Qt::DotLine));
        painter.drawLine(wc, wr);
        drawCalloutPill(painter, QPointF(wc.x(), wc.y() - rW), calloutText, selected);
        break;
    }
    case proc::MeasurementKind::Ellipse: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawEllipse(r);
        drawCalloutPill(painter, QPointF(r.center().x(), r.top()), calloutText, selected);
        break;
    }
    case proc::MeasurementKind::Rectangle: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawRect(r);
        drawCalloutPill(painter, QPointF(r.left(), r.top()), calloutText, selected);
        break;
    }
    case proc::MeasurementKind::Polygon: {
        QPolygonF poly;
        for (const auto &p : item.points) poly << imageToWidget(p);
        painter.setPen(mainPen);
        if (isDraft) {
            painter.drawPolyline(poly);
            if (!poly.isEmpty()) {
                painter.drawLine(poly.last(), imageToWidget(hoverImagePt_));
            }
        } else {
            painter.setBrush(fillColor);
            painter.drawPolygon(poly);
            if (!poly.isEmpty()) {
                drawCalloutPill(painter, poly.boundingRect().topLeft(), calloutText, selected);
            }
        }
        break;
    }
    }

    // Draw crisp control handles
    const double hr = static_cast<double>(s.measurementHandleSize());
    painter.setPen(QPen(QColor(QStringLiteral("#0F172A")), 1.2));
    painter.setBrush(selected ? mainColor : QColor(QStringLiteral("#E2E8F0")));
    for (const auto &p : item.points) {
        painter.drawEllipse(imageToWidget(p), selected ? hr : std::max(2.5, hr - 1.0),
                            selected ? hr : std::max(2.5, hr - 1.0));
    }
    painter.restore();
}

void ImageCanvas::drawMeasurements(QPainter &painter) const {
    for (const auto &m : measurements()) {
        drawSingleMeasurement(painter, m, m.id == selectedMeasurementId_, false);
    }
    if (draft_.has_value()) {
        drawSingleMeasurement(painter, *draft_, false, true);
    }
}

void ImageCanvas::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), theme::visualPalette().canvas);
    if (!hasImage()) {
        painter.setPen(QColor(QStringLiteral("#94A3B8")));
        QFont titleFont = painter.font();
        titleFont.setPointSize(11);
        titleFont.setWeight(QFont::Medium);
        painter.setFont(titleFont);
        const QRect centerBox = rect().adjusted(24, -14, -24, -14);
        painter.drawText(centerBox, Qt::AlignCenter,
                         QStringLiteral("打开图像或从「文件 → 示例图像」加载"));
        painter.setPen(QColor(QStringLiteral("#64748B")));
        QFont hintFont = painter.font();
        hintFont.setPointSize(9);
        painter.setFont(hintFont);
        painter.drawText(rect().adjusted(24, 24, -24, 24), Qt::AlignCenter,
                         QStringLiteral("左键拖动平移 · 滚轮缩放 · 右键拖动调节窗宽窗位 · 双击适应窗口"));
        return;
    }
    if (display_.isNull()) rebuildDisplay();
    painter.setRenderHint(QPainter::SmoothPixmapTransform, state_.zoom < 4.0);
    const QRectF target = targetRect();
    painter.drawImage(target, display_);
    if (showDefectOverlay_ && !defectOverlayRgba_.isNull()) {
        painter.drawImage(target, defectOverlayRgba_);
    }
    painter.setPen(QPen(QColor(255, 255, 255, 32), 1));
    painter.drawRect(target.adjusted(-0.5, -0.5, 0.5, 0.5));

    // Overlay measurements & configurable crosshair in image coordinates
    drawMeasurements(painter);
    drawCrosshair(painter);

    // Non-destructive raw/filtered badge at top-left when processed
    if (hasProcessedImage()) {
        const QString badgeText = showingRawComparison_
                                      ? QStringLiteral("原图对比中（未修改源像素）")
                                      : QStringLiteral("已滤波：%1").arg(activeFilterLabel());
        QFont bf(QStringLiteral("Microsoft YaHei UI"));
        bf.setPointSizeF(8.5);
        painter.setFont(bf);
        const QRectF br = QFontMetricsF(bf).boundingRect(badgeText);
        const QRectF pill(10.0, 10.0, br.width() + 18.0, br.height() + 10.0);
        painter.setRenderHint(QPainter::Antialiasing, true);
        painter.setBrush(showingRawComparison_ ? QColor(180, 83, 9, 220)
                                               : QColor(30, 58, 138, 220));
        painter.setPen(QPen(QColor(255, 255, 255, 80), 1.0));
        painter.drawRoundedRect(pill, 5.0, 5.0);
        painter.setPen(QColor(QStringLiteral("#F8FAFC")));
        painter.drawText(pill, Qt::AlignCenter, badgeText);
    }

    if (showHistogramOverlay_ && stats_.valid) {
        const QRectF box(width() - 224.0, 10.0, 214.0, 118.0);
        painter.setBrush(QColor(15, 20, 30, 218));
        painter.setPen(QPen(QColor(79, 148, 255, 110), 1.0));
        painter.drawRoundedRect(box, 6.0, 6.0);

        std::uint32_t peak = 1;
        for (const auto c : stats_.histogram) peak = std::max(peak, c);
        const qreal barBaseY = box.top() + 64.0;
        const qreal barLeft = box.left() + 10.0;
        const qreal barW = (box.width() - 20.0) / 64.0;
        painter.setPen(Qt::NoPen);
        painter.setBrush(QColor(QStringLiteral("#4F94FF")));
        for (std::size_t i = 0; i < 64; ++i) {
            const double hNorm =
                std::log1p(static_cast<double>(stats_.histogram[i])) /
                std::log1p(static_cast<double>(peak));
            const qreal bh = std::max(1.0, hNorm * 48.0);
            painter.drawRect(QRectF(barLeft + i * barW, barBaseY - bh,
                                    std::max(1.0, barW - 0.5), bh));
        }

        QFont statFont(QStringLiteral("Cascadia Mono"));
        statFont.setPointSizeF(8.0);
        painter.setFont(statFont);
        painter.setPen(QColor(QStringLiteral("#CBD5E1")));
        painter.drawText(
            QRectF(box.left() + 10.0, barBaseY + 6.0, box.width() - 20.0, 20.0),
            Qt::AlignLeft | Qt::AlignVCenter,
            QStringLiteral("μ %1 · σ %2")
                .arg(stats_.meanVal, 0, 'f', 0)
                .arg(stats_.stdDev, 0, 'f', 0));
        painter.setPen(stats_.saturatedRatio > 0.001
                           ? QColor(QStringLiteral("#F59E0B"))
                           : QColor(QStringLiteral("#94A3B8")));
        painter.drawText(
            QRectF(box.left() + 10.0, barBaseY + 24.0, box.width() - 20.0, 20.0),
            Qt::AlignLeft | Qt::AlignVCenter,
            QStringLiteral("Min %1 · Max %2 · Sat %3%")
                .arg(stats_.minVal, 0, 'f', 0)
                .arg(stats_.maxVal, 0, 'f', 0)
                .arg(stats_.saturatedRatio * 100.0, 0, 'f', 2));
    }
}

void ImageCanvas::resizeEvent(QResizeEvent *event) {
    QWidget::resizeEvent(event);
    if (fitPending_ && hasImage()) {
        fitToWindow();
    } else {
        clampPan();
    }
    if (onViewportChanged) onViewportChanged();
}

void ImageCanvas::wheelEvent(QWheelEvent *event) {
    if (!hasImage()) {
        QWidget::wheelEvent(event);
        return;
    }
    const int delta = event->angleDelta().y();
    if (delta == 0) {
        QWidget::wheelEvent(event);
        return;
    }
    const QPointF position = event->position();
    const QPointF imagePoint = widgetToImage(position);
    const double factor = std::pow(1.0015, static_cast<double>(delta));
    const double newZoom = std::clamp(state_.zoom * factor, kMinimumZoom, kMaximumZoom);
    if (newZoom == state_.zoom) {
        event->accept();
        return;
    }
    const QSize sz = imageSize();
    const double newWidth = sz.width() * newZoom;
    const double newHeight = sz.height() * newZoom;
    const QPointF newTopLeft(position.x() - imagePoint.x() * newZoom,
                             position.y() - imagePoint.y() * newZoom);
    const QPointF newCentre(newTopLeft.x() + newWidth * 0.5,
                            newTopLeft.y() + newHeight * 0.5);
    state_.zoom = newZoom;
    state_.panX = newCentre.x() - width() * 0.5;
    state_.panY = newCentre.y() - height() * 0.5;
    clampPan();
    update();
    notifyStateChanged();
    event->accept();
}

bool ImageCanvas::hitTestHandle(const QPointF &widgetPos,
                                std::uint64_t *outId,
                                int *outHandleIdx) const {
    const auto &items = measurements();
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        for (int i = 0; i < it->points.size(); ++i) {
            const QPointF wp = imageToWidget(it->points[i]);
            if (std::hypot(wp.x() - widgetPos.x(), wp.y() - widgetPos.y()) <= kHandleHitRadiusPx) {
                if (outId) *outId = it->id;
                if (outHandleIdx) *outHandleIdx = i;
                return true;
            }
        }
    }
    return false;
}

std::uint64_t ImageCanvas::hitTestMeasurementBody(const QPointF &widgetPos) const {
    const auto &items = measurements();
    for (auto it = items.rbegin(); it != items.rend(); ++it) {
        const auto &m = *it;
        if ((m.kind == proc::MeasurementKind::Line || m.kind == proc::MeasurementKind::Profile) &&
            m.points.size() >= 2) {
            if (pointToSegmentDistance(widgetPos, imageToWidget(m.points[0]),
                                       imageToWidget(m.points[1])) <= 7.0) {
                return m.id;
            }
        } else if (m.kind == proc::MeasurementKind::Angle && m.points.size() >= 3) {
            const QPointF w0 = imageToWidget(m.points[0]);
            const QPointF wv = imageToWidget(m.points[1]);
            const QPointF w2 = imageToWidget(m.points[2]);
            if (pointToSegmentDistance(widgetPos, w0, wv) <= 7.0 ||
                pointToSegmentDistance(widgetPos, wv, w2) <= 7.0) {
                return m.id;
            }
        } else if (m.kind == proc::MeasurementKind::Circle && m.points.size() >= 2) {
            const QPointF wc = imageToWidget(m.points[0]);
            const QPointF wr = imageToWidget(m.points[1]);
            const double r = std::hypot(wr.x() - wc.x(), wr.y() - wc.y());
            const double d = std::hypot(widgetPos.x() - wc.x(), widgetPos.y() - wc.y());
            if (std::abs(d - r) <= 8.0) return m.id;
        } else if ((m.kind == proc::MeasurementKind::Rectangle ||
                    m.kind == proc::MeasurementKind::Ellipse) &&
                   m.points.size() >= 2) {
            const QRectF r = QRectF(imageToWidget(m.points[0]),
                                    imageToWidget(m.points[1])).normalized();
            if (r.adjusted(-6, -6, 6, 6).contains(widgetPos)) return m.id;
        } else if (m.kind == proc::MeasurementKind::Polygon && m.points.size() >= 3) {
            QPolygonF poly;
            for (const auto &p : m.points) poly << imageToWidget(p);
            if (poly.containsPoint(widgetPos, Qt::OddEvenFill)) return m.id;
        }
    }
    return 0;
}

void ImageCanvas::commitDraftMeasurement() {
    if (!draft_.has_value()) return;
    proc::MeasurementItem item = std::move(*draft_);
    draft_.reset();
    item.id = allocateMeasurementId();
    const auto &buf = activeBuffer();
    if (!buf.isNull()) {
        proc::recomputeMeasurement(item, buf.readOnlyMatView(), edgeDetectOptions());
    }
    selectedMeasurementId_ = item.id;
    if (onMeasurementCommitted) {
        onMeasurementCommitted(std::move(item));
    } else {
        addMeasurementDirect(std::move(item));
    }
}

void ImageCanvas::mousePressEvent(QMouseEvent *event) {
    setFocus(Qt::MouseFocusReason);
    if (!hasImage()) {
        QWidget::mousePressEvent(event);
        return;
    }
    const QPointF wPos = event->position();
    const QPointF imgPos = widgetToImage(wPos);

    if (event->button() == Qt::RightButton) {
        if (toolMode_ == ToolMode::Polygon && draft_.has_value()) {
            if (draft_->points.size() >= 3) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                update();
            }
            event->accept();
            return;
        }
        windowing_ = true;
        lastMouse_ = wPos;
        setCursor(Qt::SizeVerCursor);
        event->accept();
        return;
    }

    if (event->button() != Qt::LeftButton) {
        QWidget::mousePressEvent(event);
        return;
    }

    if (crosshair_.enabled && (event->modifiers() & Qt::AltModifier)) {
        draggingCrosshair_ = true;
        setCrosshairPosition(QPointF(std::floor(imgPos.x()), std::floor(imgPos.y())));
        setCursor(Qt::CrossCursor);
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Pan) {
        if (hitTestCrosshair(wPos)) {
            draggingCrosshair_ = true;
            setCursor(Qt::CrossCursor);
            event->accept();
            return;
        }
        std::uint64_t hitId = 0;
        int handleIdx = -1;
        if (hitTestHandle(wPos, &hitId, &handleIdx)) {
            selectedMeasurementId_ = hitId;
            draggingHandle_ = true;
            draggingId_ = hitId;
            draggingHandleIdx_ = handleIdx;
            if (const auto *m = document()->findMeasurementMutable(hitId)) {
                dragStartSnapshot_ = *m;
            }
            setCursor(Qt::SizeAllCursor);
            update();
            if (onMeasurementsChanged) onMeasurementsChanged();
            event->accept();
            return;
        }
        const std::uint64_t bodyId = hitTestMeasurementBody(wPos);
        if (bodyId != 0 && bodyId != selectedMeasurementId_) {
            selectedMeasurementId_ = bodyId;
            update();
            if (onMeasurementsChanged) onMeasurementsChanged();
        }
        panning_ = true;
        lastMouse_ = wPos;
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Line || toolMode_ == ToolMode::Profile ||
        toolMode_ == ToolMode::Circle ||
        toolMode_ == ToolMode::Ellipse || toolMode_ == ToolMode::Rectangle) {
        proc::MeasurementItem item;
        if (toolMode_ == ToolMode::Line) item.kind = proc::MeasurementKind::Line;
        else if (toolMode_ == ToolMode::Profile) item.kind = proc::MeasurementKind::Profile;
        else if (toolMode_ == ToolMode::Circle) item.kind = proc::MeasurementKind::Circle;
        else if (toolMode_ == ToolMode::Ellipse) item.kind = proc::MeasurementKind::Ellipse;
        else item.kind = proc::MeasurementKind::Rectangle;
        const auto eo = edgeDetectOptions();
        item.autoEdgeEnabled = (toolMode_ == ToolMode::Line) && eo.enabled;
        item.caliperBandWidthPx = (toolMode_ == ToolMode::Profile) ? 3 : eo.bandWidthPx;
        item.points = {imgPos, imgPos};
        draft_ = std::move(item);
        update();
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Angle) {
        if (!draft_.has_value()) {
            proc::MeasurementItem item;
            item.kind = proc::MeasurementKind::Angle;
            item.points = {imgPos, imgPos};
            draft_ = std::move(item);
        } else if (draft_->points.size() == 2) {
            draft_->points[1] = imgPos;
            draft_->points.push_back(imgPos);
        } else if (draft_->points.size() >= 3) {
            draft_->points[2] = imgPos;
            commitDraftMeasurement();
        }
        update();
        event->accept();
        return;
    }

    if (toolMode_ == ToolMode::Polygon) {
        if (!draft_.has_value()) {
            proc::MeasurementItem item;
            item.kind = proc::MeasurementKind::Polygon;
            item.points = {imgPos};
            draft_ = std::move(item);
        } else {
            draft_->points.push_back(imgPos);
        }
        hoverImagePt_ = imgPos;
        update();
        event->accept();
        return;
    }

    QWidget::mousePressEvent(event);
}

void ImageCanvas::mouseMoveEvent(QMouseEvent *event) {
    if (!hasImage()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const QPointF position = event->position();
    const QPointF imgPos = widgetToImage(position);
    hoverImagePt_ = imgPos;

    if (draggingCrosshair_) {
        setCrosshairPosition(QPointF(std::floor(imgPos.x()), std::floor(imgPos.y())));
        updateProbe(position);
        event->accept();
        return;
    }

    if (draggingHandle_) {
        if (auto *m = document()->findMeasurementMutable(draggingId_);
            m && draggingHandleIdx_ >= 0 && draggingHandleIdx_ < m->points.size()) {
            QPointF targetPt = imgPos;
            if (m->kind == proc::MeasurementKind::Ellipse &&
                m->points.size() >= 2 &&
                (event->modifiers() & Qt::ShiftModifier)) {
                const QPointF anchor = m->points[draggingHandleIdx_ == 0 ? 1 : 0];
                const double dx = targetPt.x() - anchor.x();
                const double dy = targetPt.y() - anchor.y();
                const double side = std::max(std::abs(dx), std::abs(dy));
                targetPt = QPointF(anchor.x() + (dx >= 0.0 ? side : -side),
                                   anchor.y() + (dy >= 0.0 ? side : -side));
            }
            m->points[draggingHandleIdx_] = targetPt;
            if (onInteractiveMetrologyUpdated) {
                onInteractiveMetrologyUpdated();
            } else {
                proc::recomputeMeasurement(*m, activeBuffer().readOnlyMatView(), edgeDetectOptions());
                if (onMeasurementsChanged) onMeasurementsChanged();
            }
            update();
        }
        event->accept();
        return;
    }

    if (draft_.has_value()) {
        if (draft_->kind == proc::MeasurementKind::Line ||
            draft_->kind == proc::MeasurementKind::Profile ||
            draft_->kind == proc::MeasurementKind::Circle ||
            draft_->kind == proc::MeasurementKind::Ellipse ||
            draft_->kind == proc::MeasurementKind::Rectangle) {
            QPointF endPt = imgPos;
            if (draft_->kind == proc::MeasurementKind::Ellipse &&
                (event->modifiers() & Qt::ShiftModifier)) {
                const QPointF anchor = draft_->points[0];
                const double dx = endPt.x() - anchor.x();
                const double dy = endPt.y() - anchor.y();
                const double side = std::max(std::abs(dx), std::abs(dy));
                endPt = QPointF(anchor.x() + (dx >= 0.0 ? side : -side),
                                anchor.y() + (dy >= 0.0 ? side : -side));
            }
            draft_->points[1] = endPt;
            if (!onInteractiveMetrologyUpdated) {
                proc::recomputeMeasurement(*draft_, activeBuffer().readOnlyMatView(), edgeDetectOptions());
            } else {
                // Lightweight geometric update during interactive draft drag
                const QPointF d = draft_->points[1] - draft_->points[0];
                draft_->fullLengthPx = std::hypot(d.x(), d.y());
                draft_->widthPx = std::abs(d.x());
                draft_->heightPx = std::abs(d.y());
                draft_->radiusPx = draft_->fullLengthPx;
            }
            if (draft_->kind == proc::MeasurementKind::Profile && onMeasurementsChanged) {
                onMeasurementsChanged();
            }
        } else if (draft_->kind == proc::MeasurementKind::Angle) {
            draft_->points.back() = imgPos;
            if (draft_->points.size() >= 3) {
                proc::recomputeMeasurement(*draft_, activeBuffer().readOnlyMatView(), edgeDetectOptions());
            }
        }
        update();
        updateProbe(position);
        event->accept();
        return;
    }

    if (panning_) {
        state_.panX += position.x() - lastMouse_.x();
        state_.panY += position.y() - lastMouse_.y();
        lastMouse_ = position;
        clampPan();
        update();
        notifyStateChanged();
        event->accept();
        return;
    }
    if (windowing_) {
        const double dx = position.x() - lastMouse_.x();
        const double dy = position.y() - lastMouse_.y();
        lastMouse_ = position;
        const double maximum = maximumValue();
        state_.width = clampWindowWidth(state_.width * std::exp(dx * 0.008), maximum);
        state_.center = std::clamp(
            state_.center + dy * (state_.width / std::max(1, height())), 0.0, maximum);
        ++displayMappingVersion_;
        if (onDisplayMappingRequested) {
            onDisplayMappingRequested(state_);
        } else {
            rebuildDisplay();
        }
        update();
        notifyStateChanged();
        event->accept();
        return;
    }
    updateProbe(position);
    QWidget::mouseMoveEvent(event);
}

void ImageCanvas::mouseReleaseEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton) {
        if (draggingCrosshair_) {
            draggingCrosshair_ = false;
            updateCursorForMode();
            event->accept();
            return;
        }
        if (draggingHandle_) {
            draggingHandle_ = false;
            updateCursorForMode();
            if (auto *m = document()->findMeasurementMutable(draggingId_)) {
                bool geometryChanged = (m->points.size() != dragStartSnapshot_.points.size());
                if (!geometryChanged) {
                    for (int i = 0; i < m->points.size(); ++i) {
                        if (std::hypot(m->points[i].x() - dragStartSnapshot_.points[i].x(),
                                       m->points[i].y() - dragStartSnapshot_.points[i].y()) > 1e-6) {
                            geometryChanged = true;
                            break;
                        }
                    }
                }
                if (geometryChanged) {
                    if (onInteractiveMetrologyUpdated) {
                        onInteractiveMetrologyUpdated();
                    } else {
                        proc::recomputeMeasurement(*m, activeBuffer().readOnlyMatView(), edgeDetectOptions());
                    }
                    if (onMeasurementModified) {
                        onMeasurementModified(dragStartSnapshot_, *m);
                    }
                }
            }
            event->accept();
            return;
        }
        if (draft_.has_value() &&
            (draft_->kind == proc::MeasurementKind::Line ||
             draft_->kind == proc::MeasurementKind::Profile ||
             draft_->kind == proc::MeasurementKind::Circle ||
             draft_->kind == proc::MeasurementKind::Ellipse ||
             draft_->kind == proc::MeasurementKind::Rectangle)) {
            const double d = std::hypot(draft_->points[1].x() - draft_->points[0].x(),
                                        draft_->points[1].y() - draft_->points[0].y());
            if (d >= 2.0) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                update();
            }
            event->accept();
            return;
        }
        panning_ = false;
        updateCursorForMode();
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        windowing_ = false;
        updateCursorForMode();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void ImageCanvas::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && hasImage()) {
        if (toolMode_ == ToolMode::Polygon && draft_.has_value()) {
            if (draft_->points.size() >= 4) {
                const auto &a = draft_->points[draft_->points.size() - 1];
                const auto &b = draft_->points[draft_->points.size() - 2];
                if (std::hypot(a.x() - b.x(), a.y() - b.y()) < 2.0) {
                    draft_->points.pop_back();
                }
            }
            if (draft_->points.size() >= 3) {
                commitDraftMeasurement();
            } else {
                draft_.reset();
                update();
            }
            event->accept();
            return;
        }
        if (toolMode_ == ToolMode::Pan) {
            fitToWindow();
            event->accept();
            return;
        }
    }
    QWidget::mouseDoubleClickEvent(event);
}

void ImageCanvas::keyPressEvent(QKeyEvent *event) {
    if (hasImage()) {
        if (event->key() == Qt::Key_Escape) {
            if (draft_.has_value()) {
                cancelActiveDraft();
            } else if (toolMode_ != ToolMode::Pan) {
                setToolMode(ToolMode::Pan);
            }
            event->accept();
            return;
        }
        if ((event->key() == Qt::Key_Delete || event->key() == Qt::Key_Backspace) &&
            selectedMeasurementId_ != 0) {
            const auto id = selectedMeasurementId_;
            if (onMeasurementDeleteRequested) {
                onMeasurementDeleteRequested(id);
            } else {
                removeMeasurementDirect(id);
            }
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_Return || event->key() == Qt::Key_Enter) {
            if (toolMode_ == ToolMode::Polygon && draft_.has_value() &&
                draft_->points.size() >= 3) {
                commitDraftMeasurement();
                event->accept();
                return;
            }
        }
    }
    QWidget::keyPressEvent(event);
}

void ImageCanvas::notifyStateChanged() {
    if (onViewStateChanged) onViewStateChanged();
}

void ImageCanvas::updateProbe(const QPointF &position) {
    const auto &buf = activeBuffer();
    if (!onProbe || buf.isNull()) return;
    const QPointF imagePoint = widgetToImage(position);
    const int x = static_cast<int>(std::floor(imagePoint.x()));
    const int y = static_cast<int>(std::floor(imagePoint.y()));
    if (x < 0 || y < 0 || x >= buf.width() || y >= buf.height()) {
        onProbe(QString());
        return;
    }
    double raw = 0.0;
    if (!buf.samplePixel(x, y, &raw)) {
        onProbe(QString());
        return;
    }
    const int displayed = display_.isNull() || y >= display_.height() || x >= display_.width()
                              ? 0
                              : display_.constScanLine(y)[x];
    onProbe(QStringLiteral("像素 (%1, %2) · 原值 %3 · 显示值 %4")
                .arg(x)
                .arg(y)
                .arg(std::lround(raw))
                .arg(displayed));
}

} // namespace ct
