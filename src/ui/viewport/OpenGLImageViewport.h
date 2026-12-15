#pragma once

#include "ui/viewport/IImageViewportRenderer.h"

#include <QMetaObject>
#include <QOpenGLFunctions_3_3_Core>
#include <QOpenGLShaderProgram>
#include <QOpenGLWidget>

#include <array>
#include <cstddef>
#include <memory>

namespace ct::ui {

// Hardware-accelerated OpenGL 3.3 Core viewport:
// - Raw GL_R8 / GL_R16 / GL_R32F texture upload via dual ping-pong PBOs
// - Single-pass GLSL 330 shader for Window/Level, Gamma, Invert, 1D LUT pseudocolor,
//   and over/under exposure highlights without re-uploading source pixels
// - High-DPI antialiased QPainter 2D overlay pass after native GL rendering
// - Automatic fallback signal (`backendUnavailable`) when GL 3.3 Core is unavailable
class OpenGLImageViewport final : public QOpenGLWidget,
                                  protected QOpenGLFunctions_3_3_Core,
                                  public IImageViewportRenderer {
    Q_OBJECT
public:
    explicit OpenGLImageViewport(QWidget *parent = nullptr);
    ~OpenGLImageViewport() override;

    ViewportBackendKind backendKind() const noexcept override {
        return ViewportBackendKind::OpenGL33;
    }
    QString backendName() const override {
        return glRendererLabel_.isEmpty() ? QStringLiteral("OpenGL 3.3 Core")
                                          : glRendererLabel_;
    }
    QWidget *surfaceWidget() override { return this; }

    void setSourceBuffer(const imaging::ImageBuffer &buffer) override;
    void setRenderParams(const ViewportRenderParams &params) override;
    void setOverlayPainter(OverlayPaintFn fn) override;
    void requestRepaint() override;
    void releaseGpuResources() override;

    bool isHardwareAccelerated() const noexcept override { return !failed_; }
    std::uint64_t uploadedBufferId() const noexcept override { return uploadedBufferId_; }
    std::uint64_t textureUploadCount() const noexcept override { return textureUploadCount_; }
    std::uint64_t glContextResetCount() const noexcept override { return glContextResetCount_; }
    QImage captureRenderedFrame() override;

signals:
    void backendUnavailable(const QString &reason);

protected:
    void initializeGL() override;
    void resizeGL(int w, int h) override;
    void paintGL() override;
    void showEvent(QShowEvent *event) override;
    void hideEvent(QHideEvent *event) override;

private:
    void cleanupGlResources();
    bool uploadSourceTextureIfNeeded();
    void uploadLutTextureIfNeeded();
    void uploadOverlayTextureIfNeeded(int fbW, int fbH, qreal dpr);
    void notifyFailure(const QString &reason);

    imaging::ImageBuffer sourceBuffer_;
    ViewportRenderParams params_;
    OverlayPaintFn overlayPainter_;

    struct ShaderLocs {
        int ndcRect = -1;
        int smooth = -1;
        int imageTex = -1;
        int lutTex = -1;
        int rawScale = -1;
        int isFloat = -1;
        int low = -1;
        int lowInt = -1;
        int lowUint = -1;
        int lowFrac = -1;
        int invWidth = -1;
        int invGamma = -1;
        int invert = -1;
        int highlightSat = -1;
        int highlightLow = -1;
        int highlightHigh = -1;
        int highlightLowInt = -1;
        int highlightHighInt = -1;
        int highlightLowUint = -1;
        int highlightHighUint = -1;
    };

    std::unique_ptr<QOpenGLShaderProgram> program_;
    std::unique_ptr<QOpenGLShaderProgram> programInt_;
    std::unique_ptr<QOpenGLShaderProgram> programUint_;
    std::unique_ptr<QOpenGLShaderProgram> overlayProgram_;
    ShaderLocs locFloat_;
    ShaderLocs locInt_;
    ShaderLocs locUint_;
    GLuint vao_ = 0;
    GLuint vbo_ = 0;
    GLuint imageTex_ = 0;
    GLuint lutTex_ = 0;
    GLuint overlayTex_ = 0;
    std::array<GLuint, 2> pbos_{0, 0};
    int pboIndex_ = 0;
    std::array<GLuint, 2> overlayPbos_{0, 0};
    int overlayPboIndex_ = 0;
    QMetaObject::Connection contextDestroyConn_;

    QImage overlayImage_;
    int overlayTexW_ = 0;
    int overlayTexH_ = 0;
    std::uint64_t uploadedOverlayRev_ = 0;
    QRectF uploadedOverlayTargetRect_;
    bool uploadedOverlayShowDefect_ = false;
    bool uploadedOverlayHasImage_ = false;

    bool glInitialized_ = false;
    bool hasInitializedOnce_ = false;
    bool failed_ = false;
    bool notifiedFailure_ = false;
    int maxTextureSize_ = 4096;
    QString glRendererLabel_;

    std::uint64_t uploadedBufferId_ = 0;
    int uploadedWidth_ = 0;
    int uploadedHeight_ = 0;
    imaging::PixelFormat uploadedFormat_ = imaging::PixelFormat::Invalid;
    std::size_t allocatedTexBytes_ = 0;

    PseudocolorLut uploadedLutKind_ = PseudocolorLut::Grayscale;
    bool uploadedLutValid_ = false;

    std::uint64_t textureUploadCount_ = 0;
    std::uint64_t glContextResetCount_ = 0;

    // Cached overlay uniform location
    int locOverlayTex_ = -1;
};

} // namespace ct::ui
