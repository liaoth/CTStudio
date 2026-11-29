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

void drawCalloutPill(QPainter &painter, const QPointF &anchor, const QString &text,
                     bool selected) {
    if (text.isEmpty()) return;
    QFont font(QStringLiteral("Cascadia Mono"));
    font.setPointSizeF(8.5);
    font.setWeight(QFont::Medium);
    painter.setFont(font);
    const QFontMetricsF fm(font);
    const QRectF textRect = fm.boundingRect(text);
    const QRectF box(anchor.x() + 8.0, anchor.y() - textRect.height() - 10.0,
                     textRect.width() + 12.0, textRect.height() + 6.0);
    const auto &tok = theme::tokens();
    painter.setBrush(QColor(24, 24, 24, 232));
    painter.setPen(QPen(selected ? QColor(QStringLiteral("#CCA700")) : tok.accent, 1.0));
    painter.drawRoundedRect(box, 3.0, 3.0);
    painter.setPen(QColor(QStringLiteral("#F0F0F0")));
    painter.drawText(box, Qt::AlignCenter, text);
}

} // namespace

ImageCanvas::ImageCanvas(QWidget *parent) : QWidget(parent) {
    setObjectName(QStringLiteral("ImageCanvas"));
    setMinimumSize(240, 180);
    setMouseTracking(true);
    setFocusPolicy(Qt::StrongFocus);
    setAutoFillBackground(false);
    state_.center = 32768.0;
    state_.width = 65536.0;

    // Load persisted metrology defaults (mm/px & edge detector options)
    const auto &s = AppSettings::instance();
    pixelSpacingMm_ = s.defaultPixelSpacingMm();
    edgeOptions_.enabled = s.edgeDetectEnabled();
    edgeOptions_.mode = static_cast<proc::EdgeDetectorMode>(s.edgeDetectMode());
    edgeOptions_.bandWidthPx = s.edgeDetectBandWidth();
    edgeOptions_.smoothSigma = s.edgeDetectSmoothSigma();
    edgeOptions_.gradientThresholdRatio = s.edgeDetectThresholdRatio();
    edgeOptions_.polarity = static_cast<proc::EdgePolarity>(s.edgeDetectPolarity());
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
    normalizeImage(loaded.image);
    if (!loaded.formatDescription.isEmpty() &&
        loaded.formatDescription != QStringLiteral("Mono8") &&
        loaded.formatDescription != QStringLiteral("Mono16")) {
        formatDescription_ = loaded.formatDescription;
    }
    validBits_ = std::clamp(loaded.validBits, 8, 16);
    rawImage_ = image_;
    processedImage_ = QImage();
    hasProcessedImage_ = false;
    showingRawComparison_ = false;
    cvMatDirty_ = true;
    activeFilterLabel_.clear();
    measurements_.clear();
    draft_.reset();
    selectedMeasurementId_ = 0;

    // File-embedded physical pixel spacing takes precedence; otherwise inherit persisted default
    if (loaded.pixelSpacingMm > 1e-9) {
        pixelSpacingMm_ = loaded.pixelSpacingMm;
    } else {
        pixelSpacingMm_ = AppSettings::instance().defaultPixelSpacingMm();
    }

    sourcePath_ = path;
    fitPending_ = true;
    resetWindowToImage();
    if (loaded.hasWindowPreset && loaded.windowWidth > 0.0) {
        state_.center = std::clamp(loaded.windowCenter, 0.0, maximumValue());
        state_.width = clampWindowWidth(loaded.windowWidth, maximumValue());
    }
    if (loaded.hasGammaInvert) {
        state_.gamma = std::clamp(loaded.gamma, 0.05, 10.0);
        state_.invert = loaded.invert;
    }
    recomputeStats();
    rebuildDisplay();
    if (width() > 16 && height() > 16) {
        fitToWindow();
    }
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setImage(const QImage &image) {
    if (image.isNull()) {
        clear();
        return;
    }
    normalizeImage(image);
    rawImage_ = image_;
    processedImage_ = QImage();
    hasProcessedImage_ = false;
    showingRawComparison_ = false;
    cvMatDirty_ = true;
    activeFilterLabel_.clear();
    measurements_.clear();
    draft_.reset();
    selectedMeasurementId_ = 0;

    sourcePath_.clear();
    fitPending_ = true;
    resetWindowToImage();
    recomputeStats();
    rebuildDisplay();
    if (width() > 16 && height() > 16) {
        fitToWindow();
    }
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::updateLiveMono16Frame(int w, int h,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &formatLabel) {
    if (w <= 0 || h <= 0 || !pixels) return;
    const bool wasEmpty = image_.isNull();
    // Release shared CoW reference BEFORE scanLine() so image_ stays refcount==1
    // and never allocates/deep-copies the entire 16-bit frame buffer on every frame!
    rawImage_ = QImage();
    processedImage_ = QImage();
    hasProcessedImage_ = false;
    showingRawComparison_ = false;
    cvMatDirty_ = true;

    const bool sizeChanged = (image_.width() != w || image_.height() != h ||
                              image_.format() != QImage::Format_Grayscale16);
    if (sizeChanged) {
        image_ = QImage(w, h, QImage::Format_Grayscale16);
    }
    for (int y = 0; y < h; ++y) {
        std::memcpy(image_.scanLine(y),
                    pixels + static_cast<std::size_t>(y) * w,
                    static_cast<std::size_t>(w) * sizeof(std::uint16_t));
    }
    sixteenBit_ = true;
    validBits_ = std::clamp(validBits, 8, 16);
    sourcePath_.clear();
    formatDescription_ = formatLabel;
    recomputeStats();
    if (!measurements_.empty()) {
        recomputeAllMeasurements();
    }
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
    if (rawImage_.isNull()) {
        rawImage_ = image_;
    }
    processedImage_ = isProcessed ? working : QImage();
    hasProcessedImage_ = isProcessed;
    activeFilterLabel_ = isProcessed ? filterLabel : QString();
    showingRawComparison_ = false;
    image_ = isProcessed ? processedImage_ : rawImage_;
    cvMatDirty_ = true;
    sixteenBit_ = (image_.format() == QImage::Format_Grayscale16);
    recomputeStats();
    rebuildDisplay();
    if (!measurements_.empty()) {
        recomputeAllMeasurements();
    }
    update();
    notifyStateChanged();
}

void ImageCanvas::setCompareRaw(bool showRaw) {
    if (!hasProcessedImage_ || rawImage_.isNull()) {
        showingRawComparison_ = false;
        return;
    }
    if (showingRawComparison_ == showRaw) return;
    showingRawComparison_ = showRaw;
    image_ = showingRawComparison_ ? rawImage_ : processedImage_;
    cvMatDirty_ = true;
    sixteenBit_ = (image_.format() == QImage::Format_Grayscale16);
    recomputeStats();
    rebuildDisplay();
    update();
    notifyStateChanged();
}

void ImageCanvas::clear() {
    rawImage_ = QImage();
    processedImage_ = QImage();
    image_ = QImage();
    display_ = QImage();
    cachedCvMat_.release();
    cvMatDirty_ = true;
    sourcePath_.clear();
    formatDescription_.clear();
    activeFilterLabel_.clear();
    stats_ = FrameStats{};
    sixteenBit_ = false;
    hasProcessedImage_ = false;
    showingRawComparison_ = false;
    validBits_ = 16;
    fitPending_ = false;
    panning_ = false;
    windowing_ = false;
    state_ = ViewState{};
    measurements_.clear();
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
    edgeOptions_ = opts;
    recomputeAllMeasurements();
    update();
}

void ImageCanvas::setPixelSpacingMmDirect(double mmPerPx) {
    pixelSpacingMm_ = std::max(0.0, mmPerPx);
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setSelectedMeasurementId(std::uint64_t id) {
    if (selectedMeasurementId_ == id) return;
    selectedMeasurementId_ = id;
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

const cv::Mat &ImageCanvas::ensureCvMat() {
    if (cvMatDirty_) {
        cachedCvMat_ = image_.isNull() ? cv::Mat() : proc::qImageToCvMatCopy(image_);
        cvMatDirty_ = false;
    }
    return cachedCvMat_;
}

void ImageCanvas::addMeasurementDirect(proc::MeasurementItem item) {
    if (!image_.isNull()) {
        proc::recomputeMeasurement(item, ensureCvMat(), edgeOptions_);
    }
    if (item.id == 0) item.id = ++nextMeasurementId_;
    else nextMeasurementId_ = std::max(nextMeasurementId_, item.id);
    selectedMeasurementId_ = item.id;
    measurements_.push_back(std::move(item));
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::replaceMeasurementDirect(const proc::MeasurementItem &item) {
    for (auto &m : measurements_) {
        if (m.id == item.id) {
            m = item;
            if (!image_.isNull()) {
                proc::recomputeMeasurement(m, ensureCvMat(), edgeOptions_);
            }
            update();
            if (onMeasurementsChanged) onMeasurementsChanged();
            return;
        }
    }
}

void ImageCanvas::removeMeasurementDirect(std::uint64_t id) {
    const auto it = std::remove_if(measurements_.begin(), measurements_.end(),
                                   [id](const auto &m) { return m.id == id; });
    if (it == measurements_.end()) return;
    measurements_.erase(it, measurements_.end());
    if (selectedMeasurementId_ == id) selectedMeasurementId_ = 0;
    update();
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::setMeasurementsDirect(std::vector<proc::MeasurementItem> items) {
    measurements_ = std::move(items);
    for (const auto &m : measurements_) {
        nextMeasurementId_ = std::max(nextMeasurementId_, m.id);
    }
    recomputeAllMeasurements();
    update();
}

void ImageCanvas::recomputeAllMeasurements() {
    if (!image_.isNull() && !measurements_.empty()) {
        const cv::Mat &mat = ensureCvMat();
        for (auto &m : measurements_) {
            if (m.kind == proc::MeasurementKind::Line) {
                m.autoEdgeEnabled = edgeOptions_.enabled;
            }
            proc::recomputeMeasurement(m, mat, edgeOptions_);
        }
    }
    if (onMeasurementsChanged) onMeasurementsChanged();
}

void ImageCanvas::updateCursorForMode() {
    if (toolMode_ == ToolMode::Pan) {
        unsetCursor();
    } else {
        setCursor(Qt::CrossCursor);
    }
}

void ImageCanvas::normalizeImage(const QImage &image) {
    const auto format = image.format();
    if (format == QImage::Format_Grayscale16) {
        image_ = image;
        sixteenBit_ = true;
        validBits_ = 16;
        formatDescription_ = QStringLiteral("Mono16");
    } else if (format == QImage::Format_Grayscale8) {
        image_ = image;
        sixteenBit_ = false;
        validBits_ = 8;
        formatDescription_ = QStringLiteral("Mono8");
    } else {
        image_ = image.convertToFormat(QImage::Format_Grayscale8);
        sixteenBit_ = false;
        validBits_ = 8;
        const char *rawName =
            QMetaEnum::fromType<QImage::Format>().valueToKey(format);
        QString sourceName = rawName ? QString::fromLatin1(rawName)
                                     : QStringLiteral("源格式");
        sourceName.remove(QStringLiteral("Format_"));
        formatDescription_ = QStringLiteral("Mono8（由 %1 转换）").arg(sourceName);
    }
}

void ImageCanvas::recomputeStats() {
    stats_ = FrameStats{};
    if (image_.isNull()) return;
    const int w = image_.width();
    const int h = image_.height();
    const std::size_t total = static_cast<std::size_t>(w) * static_cast<std::size_t>(h);
    if (total == 0) return;

    std::uint64_t sum = 0;
    std::uint64_t sumSq = 0;
    std::size_t satCount = 0;
    std::uint32_t *hist = stats_.histogram.data();

    if (sixteenBit_) {
        const std::uint32_t maxPossible =
            static_cast<std::uint32_t>((1u << std::clamp(validBits_, 8, 16)) - 1u);
        const std::uint16_t satThresh =
            static_cast<std::uint16_t>(maxPossible * 995u / 1000u);
        const int shift = std::max(0, std::clamp(validBits_, 8, 16) - 6);
        std::uint16_t minV = 65535;
        std::uint16_t maxV = 0;
        for (int y = 0; y < h; ++y) {
            const auto *row =
                reinterpret_cast<const std::uint16_t *>(image_.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const std::uint16_t v = row[x];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<std::uint64_t>(v) * static_cast<std::uint64_t>(v);
                if (v >= satThresh) ++satCount;
                const unsigned int bin = static_cast<unsigned int>(v >> shift);
                ++hist[bin < 64u ? bin : 63u];
            }
        }
        stats_.minVal = static_cast<double>(minV);
        stats_.maxVal = static_cast<double>(maxV);
    } else {
        const std::uint8_t satThresh = 254;
        std::uint8_t minV = 255;
        std::uint8_t maxV = 0;
        for (int y = 0; y < h; ++y) {
            const auto *row = image_.constScanLine(y);
            for (int x = 0; x < w; ++x) {
                const std::uint8_t v = row[x];
                if (v < minV) minV = v;
                if (v > maxV) maxV = v;
                sum += v;
                sumSq += static_cast<std::uint64_t>(v) * static_cast<std::uint64_t>(v);
                if (v >= satThresh) ++satCount;
                ++hist[v >> 2];
            }
        }
        stats_.minVal = static_cast<double>(minV);
        stats_.maxVal = static_cast<double>(maxV);
    }

    stats_.valid = true;
    stats_.meanVal = static_cast<double>(sum) / static_cast<double>(total);
    const double meanSq = static_cast<double>(sumSq) / static_cast<double>(total);
    const double variance = std::max(0.0, meanSq - stats_.meanVal * stats_.meanVal);
    stats_.stdDev = std::sqrt(variance);
    stats_.saturatedRatio = static_cast<double>(satCount) / static_cast<double>(total);
}

void ImageCanvas::autoWindowLevel() {
    if (image_.isNull()) return;
    if (!stats_.valid) recomputeStats();
    const double span = std::max(16.0, stats_.maxVal - stats_.minVal);
    applyWindowLevel(stats_.minVal + span * 0.5, span, state_.gamma, state_.invert);
}

void ImageCanvas::setHistogramOverlayVisible(bool visible) {
    if (showHistogramOverlay_ == visible) return;
    showHistogramOverlay_ = visible;
    update();
}

double ImageCanvas::maximumValue() const {
    return sixteenBit_ ? 65535.0 : 255.0;
}

void ImageCanvas::resetWindowToImage() {
    const double maximum = maximumValue();
    state_.center = maximum * 0.5;
    state_.width = maximum + 1.0;
    state_.gamma = 1.0;
    state_.invert = false;
}

void ImageCanvas::rebuildDisplay() {
    if (image_.isNull()) {
        display_ = QImage();
        return;
    }
    if (!sixteenBit_ && !state_.invert && state_.gamma == 1.0 &&
        std::abs(state_.center - 127.5) < 1e-6 &&
        std::abs(state_.width - 256.0) < 1e-6) {
        display_ = image_;
        return;
    }
    if (display_.size() != image_.size() ||
        display_.format() != QImage::Format_Grayscale8) {
        display_ = QImage(image_.size(), QImage::Format_Grayscale8);
    }
    if (display_.isNull()) {
        return;
    }

    const int maximum = sixteenBit_ ? 65535 : 255;
    const bool lutMatches =
        lutValid_ &&
        lutSixteenBit_ == sixteenBit_ &&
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
        lutSixteenBit_ = sixteenBit_;
        lutCenter_ = state_.center;
        lutWidth_ = state_.width;
        lutGamma_ = state_.gamma;
        lutInvert_ = state_.invert;
    }

    const quint8 *lut = cachedLut_.data();
    const int width = image_.width();
    const int height = image_.height();
    for (int y = 0; y < height; ++y) {
        auto *out = display_.scanLine(y);
        if (sixteenBit_) {
            const auto *in = reinterpret_cast<const quint16 *>(
                image_.constScanLine(y));
            for (int x = 0; x < width; ++x) {
                out[x] = lut[in[x]];
            }
        } else {
            const auto *in = image_.constScanLine(y);
            for (int x = 0; x < width; ++x) {
                out[x] = lut[in[x]];
            }
        }
    }
}

QRectF ImageCanvas::targetRect() const {
    if (image_.isNull()) return {};
    const double scaledWidth = image_.width() * state_.zoom;
    const double scaledHeight = image_.height() * state_.zoom;
    const QPointF centre(width() * 0.5 + state_.panX,
                         height() * 0.5 + state_.panY);
    return QRectF(centre.x() - scaledWidth * 0.5,
                  centre.y() - scaledHeight * 0.5, scaledWidth, scaledHeight);
}

void ImageCanvas::clampPan() {
    if (image_.isNull()) {
        state_.panX = 0.0;
        state_.panY = 0.0;
        return;
    }
    const double scaledW = image_.width() * state_.zoom;
    const double scaledH = image_.height() * state_.zoom;
    const double maxPanX = scaledW > width() ? scaledW * 0.5 : 0.0;
    const double maxPanY = scaledH > height() ? scaledH * 0.5 : 0.0;
    state_.panX = std::clamp(state_.panX, -maxPanX, maxPanX);
    state_.panY = std::clamp(state_.panY, -maxPanY, maxPanY);
}

void ImageCanvas::setPan(const QPointF &pan, bool notify) {
    if (image_.isNull()) return;
    state_.panX = std::isfinite(pan.x()) ? pan.x() : 0.0;
    state_.panY = std::isfinite(pan.y()) ? pan.y() : 0.0;
    fitPending_ = false;
    clampPan();
    update();
    if (notify) notifyStateChanged();
}

QPointF ImageCanvas::widgetToImage(const QPointF &position) const {
    if (image_.isNull() || state_.zoom <= 0.0) return {};
    const QRectF target = targetRect();
    return QPointF((position.x() - target.left()) / state_.zoom,
                   (position.y() - target.top()) / state_.zoom);
}

QPointF ImageCanvas::imageToWidget(const QPointF &imgPos) const {
    if (image_.isNull()) return {};
    const QRectF target = targetRect();
    return QPointF(target.left() + imgPos.x() * state_.zoom,
                   target.top() + imgPos.y() * state_.zoom);
}

void ImageCanvas::setViewState(const ViewState &state, bool notify) {
    if (image_.isNull()) {
        state_ = state;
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
    if (displayDirty) rebuildDisplay();
    update();
    if (notify) notifyStateChanged();
}

void ImageCanvas::fitToWindow() {
    if (image_.isNull()) return;
    const double availableWidth = std::max(16, width() - 16);
    const double availableHeight = std::max(16, height() - 16);
    const double scaleX = availableWidth / image_.width();
    const double scaleY = availableHeight / image_.height();
    state_.zoom = std::clamp(std::min(scaleX, scaleY), kMinimumZoom, kMaximumZoom);
    state_.panX = 0.0;
    state_.panY = 0.0;
    fitPending_ = false;
    update();
    notifyStateChanged();
}

void ImageCanvas::actualSize() {
    if (image_.isNull()) return;
    state_.zoom = 1.0;
    state_.panX = 0.0;
    state_.panY = 0.0;
    update();
    notifyStateChanged();
}

void ImageCanvas::applyWindowLevel(double center, double width, double gamma,
                                   bool invert) {
    if (image_.isNull()) return;
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    rebuildDisplay();
    update();
    notifyStateChanged();
}

void ImageCanvas::drawSingleMeasurement(QPainter &painter,
                                        const proc::MeasurementItem &item,
                                        bool selected,
                                        bool isDraft) const {
    if (item.points.isEmpty()) return;
    const QColor mainColor = selected
                                 ? QColor(QStringLiteral("#F59E0B"))
                                 : (isDraft ? QColor(QStringLiteral("#38BDF8"))
                                            : QColor(QStringLiteral("#4F94FF")));
    const QColor fillColor = selected ? QColor(245, 158, 11, 32)
                                      : QColor(56, 189, 248, 28);
    QPen mainPen(mainColor, selected ? 2.2 : 1.7);
    if (isDraft) mainPen.setStyle(Qt::DashLine);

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
        drawCalloutPill(painter, (w1 + w2) * 0.5,
                        item.primaryDisplayText(pixelSpacingMm_), selected);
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
                drawCalloutPill(painter, wv,
                                item.primaryDisplayText(pixelSpacingMm_), selected);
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
        drawCalloutPill(painter, QPointF(wc.x(), wc.y() - rW),
                        item.primaryDisplayText(pixelSpacingMm_), selected);
        break;
    }
    case proc::MeasurementKind::Ellipse: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawEllipse(r);
        drawCalloutPill(painter, QPointF(r.center().x(), r.top()),
                        item.primaryDisplayText(pixelSpacingMm_), selected);
        break;
    }
    case proc::MeasurementKind::Rectangle: {
        if (item.points.size() < 2) break;
        const QRectF r = QRectF(imageToWidget(item.points[0]),
                                imageToWidget(item.points[1])).normalized();
        painter.setPen(mainPen);
        painter.setBrush(fillColor);
        painter.drawRect(r);
        drawCalloutPill(painter, QPointF(r.left(), r.top()),
                        item.primaryDisplayText(pixelSpacingMm_), selected);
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
                drawCalloutPill(painter, poly.boundingRect().topLeft(),
                                item.primaryDisplayText(pixelSpacingMm_), selected);
            }
        }
        break;
    }
    }

    // Draw crisp control handles
    painter.setPen(QPen(QColor(QStringLiteral("#0F172A")), 1.2));
    painter.setBrush(selected ? QColor(QStringLiteral("#F59E0B"))
                              : QColor(QStringLiteral("#E2E8F0")));
    for (const auto &p : item.points) {
        painter.drawEllipse(imageToWidget(p), selected ? 4.5 : 3.5,
                            selected ? 4.5 : 3.5);
    }
    painter.restore();
}

void ImageCanvas::drawMeasurements(QPainter &painter) const {
    for (const auto &m : measurements_) {
        drawSingleMeasurement(painter, m, m.id == selectedMeasurementId_, false);
    }
    if (draft_.has_value()) {
        drawSingleMeasurement(painter, *draft_, false, true);
    }
}

void ImageCanvas::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), theme::visualPalette().canvas);
    if (image_.isNull()) {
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
    painter.setPen(QPen(QColor(255, 255, 255, 32), 1));
    painter.drawRect(target.adjusted(-0.5, -0.5, 0.5, 0.5));

    // Overlay measurements in image coordinates
    drawMeasurements(painter);

    // Non-destructive raw/filtered badge at top-left when processed
    if (hasProcessedImage_) {
        const QString badgeText = showingRawComparison_
                                      ? QStringLiteral("原图对比中（未修改源像素）")
                                      : QStringLiteral("已滤波：%1").arg(activeFilterLabel_);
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
    if (fitPending_ && !image_.isNull()) {
        fitToWindow();
    } else {
        clampPan();
    }
    if (onViewportChanged) onViewportChanged();
}

void ImageCanvas::wheelEvent(QWheelEvent *event) {
    if (image_.isNull()) {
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
    const double newWidth = image_.width() * newZoom;
    const double newHeight = image_.height() * newZoom;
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
    for (auto it = measurements_.rbegin(); it != measurements_.rend(); ++it) {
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
    for (auto it = measurements_.rbegin(); it != measurements_.rend(); ++it) {
        const auto &m = *it;
        if (m.kind == proc::MeasurementKind::Line && m.points.size() >= 2) {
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
    item.id = ++nextMeasurementId_;
    if (!image_.isNull()) {
        proc::recomputeMeasurement(item, ensureCvMat(), edgeOptions_);
    }
    if (onMeasurementCommitted) {
        onMeasurementCommitted(std::move(item));
    } else {
        addMeasurementDirect(std::move(item));
    }
}

void ImageCanvas::mousePressEvent(QMouseEvent *event) {
    setFocus(Qt::MouseFocusReason);
    if (image_.isNull()) {
        QWidget::mousePressEvent(event);
        return;
    }
    const QPointF wPos = event->position();
    const QPointF imgPos = widgetToImage(wPos);

    if (event->button() == Qt::RightButton) {
        // Right-click closes Polygon draft cleanly when >= 3 points!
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

    // Pan / Select / Drag Handle mode
    if (toolMode_ == ToolMode::Pan) {
        std::uint64_t hitId = 0;
        int handleIdx = -1;
        if (hitTestHandle(wPos, &hitId, &handleIdx)) {
            selectedMeasurementId_ = hitId;
            draggingHandle_ = true;
            draggingId_ = hitId;
            draggingHandleIdx_ = handleIdx;
            for (const auto &m : measurements_) {
                if (m.id == hitId) {
                    dragStartSnapshot_ = m;
                    break;
                }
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

    // Measurement drawing tools
    if (toolMode_ == ToolMode::Line || toolMode_ == ToolMode::Circle ||
        toolMode_ == ToolMode::Ellipse || toolMode_ == ToolMode::Rectangle) {
        proc::MeasurementItem item;
        if (toolMode_ == ToolMode::Line) item.kind = proc::MeasurementKind::Line;
        else if (toolMode_ == ToolMode::Circle) item.kind = proc::MeasurementKind::Circle;
        else if (toolMode_ == ToolMode::Ellipse) item.kind = proc::MeasurementKind::Ellipse;
        else item.kind = proc::MeasurementKind::Rectangle;
        item.autoEdgeEnabled = edgeOptions_.enabled;
        item.caliperBandWidthPx = edgeOptions_.bandWidthPx;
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
    if (image_.isNull()) {
        QWidget::mouseMoveEvent(event);
        return;
    }
    const QPointF position = event->position();
    const QPointF imgPos = widgetToImage(position);
    hoverImagePt_ = imgPos;

    if (draggingHandle_) {
        for (auto &m : measurements_) {
            if (m.id == draggingId_ &&
                draggingHandleIdx_ >= 0 &&
                draggingHandleIdx_ < m.points.size()) {
                QPointF targetPt = imgPos;
                if (m.kind == proc::MeasurementKind::Ellipse &&
                    m.points.size() >= 2 &&
                    (event->modifiers() & Qt::ShiftModifier)) {
                    const QPointF anchor = m.points[draggingHandleIdx_ == 0 ? 1 : 0];
                    const double dx = targetPt.x() - anchor.x();
                    const double dy = targetPt.y() - anchor.y();
                    const double side = std::max(std::abs(dx), std::abs(dy));
                    targetPt = QPointF(anchor.x() + (dx >= 0.0 ? side : -side),
                                       anchor.y() + (dy >= 0.0 ? side : -side));
                }
                m.points[draggingHandleIdx_] = targetPt;
                proc::recomputeMeasurement(m, ensureCvMat(), edgeOptions_);
                update();
                if (onMeasurementsChanged) onMeasurementsChanged();
                break;
            }
        }
        event->accept();
        return;
    }

    if (draft_.has_value()) {
        if (draft_->kind == proc::MeasurementKind::Line ||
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
            proc::recomputeMeasurement(*draft_, ensureCvMat(), edgeOptions_);
        } else if (draft_->kind == proc::MeasurementKind::Angle) {
            draft_->points.back() = imgPos;
            if (draft_->points.size() >= 3) {
                proc::recomputeMeasurement(*draft_, ensureCvMat(), edgeOptions_);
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
        rebuildDisplay();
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
        if (draggingHandle_) {
            draggingHandle_ = false;
            updateCursorForMode();
            for (const auto &m : measurements_) {
                if (m.id == draggingId_) {
                    if (onMeasurementModified) {
                        onMeasurementModified(dragStartSnapshot_, m);
                    }
                    break;
                }
            }
            event->accept();
            return;
        }
        if (draft_.has_value() &&
            (draft_->kind == proc::MeasurementKind::Line ||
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
    if (event->button() == Qt::LeftButton && !image_.isNull()) {
        if (toolMode_ == ToolMode::Polygon && draft_.has_value()) {
            // Double click also adds a duplicate point on press; pop if identical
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
    if (!image_.isNull()) {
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
        if (event->key() == Qt::Key_F) {
            fitToWindow();
            event->accept();
            return;
        }
        if (event->key() == Qt::Key_1) {
            actualSize();
            event->accept();
            return;
        }
    }
    QWidget::keyPressEvent(event);
}

void ImageCanvas::notifyStateChanged() {
    if (onViewStateChanged) onViewStateChanged();
}

void ImageCanvas::updateProbe(const QPointF &position) {
    if (!onProbe || image_.isNull()) return;
    const QPointF imagePoint = widgetToImage(position);
    const int x = static_cast<int>(std::floor(imagePoint.x()));
    const int y = static_cast<int>(std::floor(imagePoint.y()));
    if (x < 0 || y < 0 || x >= image_.width() || y >= image_.height()) {
        onProbe(QString());
        return;
    }
    int raw = 0;
    if (sixteenBit_) {
        const auto *line = reinterpret_cast<const quint16 *>(
            image_.constScanLine(y));
        raw = line[x];
    } else {
        raw = image_.constScanLine(y)[x];
    }
    const int displayed = display_.isNull() || y >= display_.height()
                              ? 0
                              : display_.constScanLine(y)[x];
    onProbe(QStringLiteral("像素 (%1, %2) · 原值 %3 · 显示值 %4")
                .arg(x)
                .arg(y)
                .arg(raw)
                .arg(displayed));
}

} // namespace ct
