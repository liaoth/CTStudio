#pragma once

// Abstract viewport rendering contract for CTStudio's ImageCanvas.
// Supports OpenGL 3.3 Core hardware-accelerated display (GL_R16 / GL_R32F +
// double PBO + GLSL W/L/Gamma/Invert/LUT shader), CPU QPainter fallback, and a
// reserved slot for future QRhiWidget backends without leaking GPU headers into
// callers or WorkbenchKit.

#include "imaging/ImageBuffer.h"

#include <QColor>
#include <QImage>
#include <QRectF>
#include <QSize>
#include <QString>

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

class QPainter;
class QWidget;

namespace ct::ui {

enum class ViewportBackendKind : int {
    Software = 0,
    OpenGL33 = 1,
    RhiReserved = 2
};

enum class PseudocolorLut : int {
    Grayscale = 0,
    HotIron = 1,
    Viridis = 2,
    Rainbow = 3
};

struct ViewportRenderParams {
    QRectF targetRect;
    QSize viewportSize;
    QColor canvasBackground = QColor(QStringLiteral("#0B0E14"));

    double center = 32768.0;
    double width = 65536.0;
    double gamma = 1.0;
    bool invert = false;
    bool smoothFiltering = true;

    PseudocolorLut pseudocolor = PseudocolorLut::Grayscale;
    bool highlightSaturation = false;
    double highlightLow = 0.0;
    double highlightHigh = 65535.0;

    QImage defectOverlayRgba;
    bool showDefectOverlay = false;
    std::uint64_t overlayRevision = 1;

    // CPU-prepared 8-bit grayscale display image used by SoftwareImageViewport
    // (never required by GPU backend, which maps source ImageBuffer directly).
    QImage softwareDisplayImage;
};

using OverlayPaintFn = std::function<void(QPainter &, const QSize &)>;

class IImageViewportRenderer {
public:
    virtual ~IImageViewportRenderer() = default;

    virtual ViewportBackendKind backendKind() const noexcept = 0;
    virtual QString backendName() const = 0;
    virtual QWidget *surfaceWidget() = 0;

    virtual void setSourceBuffer(const imaging::ImageBuffer &buffer) = 0;
    virtual void setRenderParams(const ViewportRenderParams &params) = 0;
    virtual void setOverlayPainter(OverlayPaintFn fn) = 0;
    virtual void requestRepaint() = 0;
    virtual void releaseGpuResources() = 0;

    virtual bool isHardwareAccelerated() const noexcept = 0;
    virtual std::uint64_t uploadedBufferId() const noexcept = 0;
    virtual std::uint64_t textureUploadCount() const noexcept = 0;
    virtual std::uint64_t glContextResetCount() const noexcept = 0;
    virtual QImage captureRenderedFrame() = 0;
};

// Shared 256-entry RGBA lookup table used identically by GPU 1D LUT texture
// and CPU software pseudocolor rendering.
const std::array<QRgb, 256> &pseudocolorLutTable(PseudocolorLut lut) noexcept;

class ViewportRenderSettings final {
public:
    static constexpr std::size_t kDefaultVramBudgetBytes = 512ULL * 1024ULL * 1024ULL;

    // Must be called BEFORE creating QApplication / QGuiApplication.
    // Sets Qt::AA_ShareOpenGLContexts and configures OpenGL 3.3 Core profile
    // unless --software-render or CTSTUDIO_SOFTWARE_RENDER=1 is present.
    static void configureApplicationOpenGL(int argc = 0, char **argv = nullptr);

    static void setForceSoftwareRender(bool force) noexcept;
    static bool isForceSoftwareRender() noexcept;

    static void setVramBudgetBytes(std::size_t bytes) noexcept;
    static std::size_t vramBudgetBytes() noexcept;

    // Global LRU VRAM manager for hidden viewports.
    static void registerViewport(IImageViewportRenderer *viewport);
    static void unregisterViewport(IImageViewportRenderer *viewport);
    static void notifyViewportTextureBytes(IImageViewportRenderer *viewport,
                                           std::size_t bytes,
                                           bool visible);
    static std::size_t totalAllocatedVramBytes() noexcept;
};

std::unique_ptr<IImageViewportRenderer> createViewportRenderer(
    QWidget *parent,
    bool forceSoftware = false);

} // namespace ct::ui
