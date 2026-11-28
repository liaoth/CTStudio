#include "ImageCanvas.h"
#include "Theme.h"

#include <QImageReader>
#include <QKeyEvent>
#include <QMetaEnum>
#include <QMouseEvent>
#include <QPainter>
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

double clampWindowWidth(double width, double maximum) {
    return std::clamp(width, 1.0, std::max(1.0, maximum * 4.0));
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
}

bool ImageCanvas::loadImage(const QString &path, QString *error) {
    QImageReader reader(path);
    reader.setAutoTransform(true);
    const QImage loaded = reader.read();
    if (loaded.isNull()) {
        if (error) {
            *error = QStringLiteral("无法读取图像：%1").arg(reader.errorString());
        }
        return false;
    }
    normalizeImage(loaded);
    sourcePath_ = path;
    fitPending_ = true;
    resetWindowToImage();
    recomputeStats();
    rebuildDisplay();
    if (width() > 16 && height() > 16) {
        fitToWindow();
    }
    update();
    return true;
}

void ImageCanvas::setImage(const QImage &image) {
    if (image.isNull()) {
        clear();
        return;
    }
    normalizeImage(image);
    sourcePath_.clear();
    fitPending_ = true;
    resetWindowToImage();
    recomputeStats();
    rebuildDisplay();
    if (width() > 16 && height() > 16) {
        fitToWindow();
    }
    update();
}

void ImageCanvas::updateLiveMono16Frame(int w, int h,
                                        const std::uint16_t *pixels,
                                        int validBits,
                                        const QString &formatLabel) {
    if (w <= 0 || h <= 0 || !pixels) return;
    const bool wasEmpty = image_.isNull();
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
    if (wasEmpty) {
        autoWindowLevel();
        if (width() > 16 && height() > 16) {
            fitToWindow();
        } else {
            fitPending_ = true;
        }
    } else {
        // Section 11: Preserve user's zoom, pan, window/level, and invert!
        rebuildDisplay();
        clampPan();
        update();
        notifyStateChanged();
    }
}

void ImageCanvas::clear() {
    image_ = QImage();
    display_ = QImage();
    sourcePath_.clear();
    formatDescription_.clear();
    stats_ = FrameStats{};
    sixteenBit_ = false;
    validBits_ = 16;
    fitPending_ = false;
    panning_ = false;
    windowing_ = false;
    state_ = ViewState{};
    update();
    if (onViewportChanged) {
        onViewportChanged();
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

    const double maxPossible = sixteenBit_
                                   ? static_cast<double>((1 << validBits_) - 1)
                                   : 255.0;
    const double satThresh = maxPossible * 0.995;
    double minV = std::numeric_limits<double>::max();
    double maxV = 0.0;
    double sum = 0.0;
    double sumSq = 0.0;
    std::size_t satCount = 0;

    for (int y = 0; y < h; ++y) {
        if (sixteenBit_) {
            const auto *row =
                reinterpret_cast<const std::uint16_t *>(image_.constScanLine(y));
            for (int x = 0; x < w; ++x) {
                const double v = row[x];
                minV = std::min(minV, v);
                maxV = std::max(maxV, v);
                sum += v;
                sumSq += v * v;
                if (v >= satThresh) ++satCount;
                const int bin = std::clamp(
                    static_cast<int>(v * 63.999 / std::max(1.0, maxPossible)), 0, 63);
                ++stats_.histogram[static_cast<std::size_t>(bin)];
            }
        } else {
            const auto *row = image_.constScanLine(y);
            for (int x = 0; x < w; ++x) {
                const double v = row[x];
                minV = std::min(minV, v);
                maxV = std::max(maxV, v);
                sum += v;
                sumSq += v * v;
                if (v >= satThresh) ++satCount;
                const int bin = std::clamp(static_cast<int>(v * 64 / 256), 0, 63);
                ++stats_.histogram[static_cast<std::size_t>(bin)];
            }
        }
    }
    stats_.valid = true;
    stats_.minVal = minV;
    stats_.maxVal = maxV;
    stats_.meanVal = sum / static_cast<double>(total);
    const double variance =
        std::max(0.0, sumSq / static_cast<double>(total) - stats_.meanVal * stats_.meanVal);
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
    const double low = state_.center - state_.width * 0.5;
    const double inverseWidth = 1.0 / std::max(1.0, state_.width);
    const double inverseGamma = 1.0 / std::max(0.05, state_.gamma);
    std::vector<quint8> lookup(static_cast<std::size_t>(maximum) + 1);
    quint8 *lutWrite = lookup.data();
    for (int value = 0; value <= maximum; ++value) {
        double mapped = (value - low) * inverseWidth;
        mapped = std::clamp(mapped, 0.0, 1.0);
        if (state_.gamma != 1.0) {
            mapped = std::pow(mapped, inverseGamma);
        }
        if (state_.invert) {
            mapped = 1.0 - mapped;
        }
        lutWrite[value] =
            static_cast<quint8>(std::lround(mapped * 255.0));
    }

    const quint8 *lut = lookup.data();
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
    if (image_.isNull()) {
        return {};
    }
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
    if (image_.isNull()) {
        return;
    }
    state_.panX = std::isfinite(pan.x()) ? pan.x() : 0.0;
    state_.panY = std::isfinite(pan.y()) ? pan.y() : 0.0;
    fitPending_ = false;
    clampPan();
    update();
    if (notify) {
        notifyStateChanged();
    }
}

QPointF ImageCanvas::widgetToImage(const QPointF &position) const {
    if (image_.isNull() || state_.zoom <= 0.0) {
        return {};
    }
    const QRectF target = targetRect();
    return QPointF((position.x() - target.left()) / state_.zoom,
                   (position.y() - target.top()) / state_.zoom);
}

void ImageCanvas::setViewState(const ViewState &state, bool notify) {
    if (image_.isNull()) {
        state_ = state;
        return;
    }
    const double maximum = maximumValue();
    state_.zoom = std::clamp(
        std::isfinite(state.zoom) ? state.zoom : 1.0, kMinimumZoom,
        kMaximumZoom);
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
        rebuildDisplay();
    }
    update();
    if (notify) {
        notifyStateChanged();
    }
}

void ImageCanvas::fitToWindow() {
    if (image_.isNull()) {
        return;
    }
    const double availableWidth = std::max(16, width() - 16);
    const double availableHeight = std::max(16, height() - 16);
    const double scaleX = availableWidth / image_.width();
    const double scaleY = availableHeight / image_.height();
    state_.zoom =
        std::clamp(std::min(scaleX, scaleY), kMinimumZoom, kMaximumZoom);
    state_.panX = 0.0;
    state_.panY = 0.0;
    fitPending_ = false;
    update();
    notifyStateChanged();
}

void ImageCanvas::actualSize() {
    if (image_.isNull()) {
        return;
    }
    state_.zoom = 1.0;
    state_.panX = 0.0;
    state_.panY = 0.0;
    update();
    notifyStateChanged();
}

void ImageCanvas::applyWindowLevel(double center, double width, double gamma,
                                   bool invert) {
    if (image_.isNull()) {
        return;
    }
    const double maximum = maximumValue();
    state_.center = std::clamp(center, 0.0, maximum);
    state_.width = clampWindowWidth(width, maximum);
    state_.gamma = std::clamp(gamma, 0.05, 10.0);
    state_.invert = invert;
    rebuildDisplay();
    update();
    notifyStateChanged();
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
    if (display_.isNull()) {
        rebuildDisplay();
    }
    painter.setRenderHint(QPainter::SmoothPixmapTransform,
                          state_.zoom < 4.0);
    const QRectF target = targetRect();
    painter.drawImage(target, display_);
    painter.setPen(QPen(QColor(255, 255, 255, 32), 1));
    painter.drawRect(target.adjusted(-0.5, -0.5, 0.5, 0.5));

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
    if (onViewportChanged) {
        onViewportChanged();
    }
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
    const double newZoom = std::clamp(state_.zoom * factor, kMinimumZoom,
                                      kMaximumZoom);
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

void ImageCanvas::mousePressEvent(QMouseEvent *event) {
    setFocus(Qt::MouseFocusReason);
    if (image_.isNull()) {
        QWidget::mousePressEvent(event);
        return;
    }
    if (event->button() == Qt::LeftButton) {
        panning_ = true;
        lastMouse_ = event->position();
        setCursor(Qt::ClosedHandCursor);
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        windowing_ = true;
        lastMouse_ = event->position();
        setCursor(Qt::SizeVerCursor);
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
        state_.width = clampWindowWidth(state_.width * std::exp(dx * 0.008),
                                        maximum);
        state_.center = std::clamp(
            state_.center + dy * (state_.width / std::max(1, height())),
            0.0, maximum);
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
        panning_ = false;
        unsetCursor();
        event->accept();
        return;
    }
    if (event->button() == Qt::RightButton) {
        windowing_ = false;
        unsetCursor();
        event->accept();
        return;
    }
    QWidget::mouseReleaseEvent(event);
}

void ImageCanvas::mouseDoubleClickEvent(QMouseEvent *event) {
    if (event->button() == Qt::LeftButton && !image_.isNull()) {
        fitToWindow();
        event->accept();
        return;
    }
    QWidget::mouseDoubleClickEvent(event);
}

void ImageCanvas::keyPressEvent(QKeyEvent *event) {
    if (!image_.isNull()) {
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
    if (onViewStateChanged) {
        onViewStateChanged();
    }
}

void ImageCanvas::updateProbe(const QPointF &position) {
    if (!onProbe || image_.isNull()) {
        return;
    }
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
