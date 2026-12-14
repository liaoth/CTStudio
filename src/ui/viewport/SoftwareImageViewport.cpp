#include "ui/viewport/SoftwareImageViewport.h"

#include <QPainter>
#include <QPaintEvent>

namespace ct::ui {

SoftwareImageViewport::SoftwareImageViewport(QWidget *parent)
    : QWidget(parent) {
    setObjectName(QStringLiteral("SoftwareImageViewport"));
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setFocusPolicy(Qt::NoFocus);
    setAutoFillBackground(false);
}

void SoftwareImageViewport::setSourceBuffer(const imaging::ImageBuffer &buffer) {
    if (buffer.bufferId() != sourceBuffer_.bufferId() && !buffer.isNull()) {
        ++uploadCount_;
    }
    sourceBuffer_ = buffer;
}

void SoftwareImageViewport::setRenderParams(const ViewportRenderParams &params) {
    params_ = params;
}

void SoftwareImageViewport::setOverlayPainter(OverlayPaintFn fn) {
    overlayPainter_ = std::move(fn);
}

void SoftwareImageViewport::requestRepaint() {
    update();
}

QImage SoftwareImageViewport::buildStyledImageIfNeeded() const {
    const QImage &gray = params_.softwareDisplayImage;
    if (gray.isNull()) return {};
    if (params_.pseudocolor == PseudocolorLut::Grayscale && !params_.highlightSaturation) {
        return gray;
    }

    const auto &lut = pseudocolorLutTable(params_.pseudocolor);
    QImage argb(gray.size(), QImage::Format_ARGB32);
    if (argb.isNull()) return gray;

    const int w = gray.width();
    const int h = gray.height();
    const bool checkSat = params_.highlightSaturation && !sourceBuffer_.isNull() &&
                          sourceBuffer_.width() == w && sourceBuffer_.height() == h;

    for (int y = 0; y < h; ++y) {
        const auto *gLine = gray.constScanLine(y);
        auto *dstLine = reinterpret_cast<QRgb *>(argb.scanLine(y));
        for (int x = 0; x < w; ++x) {
            const QRgb rgb = lut[gLine[x]];
            if (checkSat) {
                double rawVal = 0.0;
                if (sourceBuffer_.samplePixel(x, y, &rawVal)) {
                    if (rawVal >= params_.highlightHigh) {
                        dstLine[x] = qRgba(255, 64, 51, 255);
                        continue;
                    }
                    if (rawVal <= params_.highlightLow) {
                        dstLine[x] = qRgba(38, 140, 255, 255);
                        continue;
                    }
                }
            }
            dstLine[x] = rgb;
        }
    }
    return argb;
}

QImage SoftwareImageViewport::captureRenderedFrame() {
    // A newly installed fallback surface can still have Qt's default child
    // size before the next layout pass. The canvas already supplied its size
    // together with the target rect and overlay coordinates for this frame.
    const QSize sz = params_.viewportSize.isEmpty() ? size() : params_.viewportSize;
    if (sz.isEmpty()) return {};
    if (size() != sz) resize(sz);
    const qreal dpr = devicePixelRatioF();
    const QSize physSize(std::max(1, qRound(sz.width() * dpr)),
                         std::max(1, qRound(sz.height() * dpr)));
    QImage frame(physSize, QImage::Format_RGBA8888);
    frame.setDevicePixelRatio(dpr);
    frame.fill(params_.canvasBackground);
    render(&frame);
    return frame;
}

void SoftwareImageViewport::paintEvent(QPaintEvent *) {
    QPainter painter(this);
    painter.fillRect(rect(), params_.canvasBackground);

    const QImage drawImg = buildStyledImageIfNeeded();
    if (!drawImg.isNull() && !params_.targetRect.isEmpty()) {
        painter.setRenderHint(QPainter::SmoothPixmapTransform, params_.smoothFiltering);
        painter.drawImage(params_.targetRect, drawImg);
        if (params_.showDefectOverlay && !params_.defectOverlayRgba.isNull()) {
            painter.drawImage(params_.targetRect, params_.defectOverlayRgba);
        }
        painter.setPen(QPen(QColor(255, 255, 255, 32), 1));
        painter.drawRect(params_.targetRect.adjusted(-0.5, -0.5, 0.5, 0.5));
    }

    if (overlayPainter_) {
        painter.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing, true);
        overlayPainter_(painter, size());
    }
}

} // namespace ct::ui
