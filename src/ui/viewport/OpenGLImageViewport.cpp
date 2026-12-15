#include "ui/viewport/OpenGLImageViewport.h"

#include "Logging.h"

#include <QHideEvent>
#include <QMetaObject>
#include <QOpenGLContext>
#include <QPainter>
#include <QShowEvent>
#include <QSurfaceFormat>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <vector>

namespace ct::ui {
namespace {

constexpr const char *kVertexShaderSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec2 a_pos;
uniform vec4 u_ndcRect;
out vec2 v_uv;
void main() {
    vec2 p = mix(u_ndcRect.xy, u_ndcRect.zw, a_pos);
    gl_Position = vec4(p, 0.0, 1.0);
    v_uv = a_pos;
}
)GLSL";

constexpr const char *kFragmentShaderSrc = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 fragColor;

uniform sampler2D u_imageTex;
uniform int u_smooth;
uniform sampler2D u_lutTex;
uniform float u_rawScale;
uniform int u_isFloat;
uniform float u_low;
uniform float u_invWidth;
uniform float u_invGamma;
uniform int u_invert;
uniform int u_highlightSat;
uniform float u_highlightLow;
uniform float u_highlightHigh;

// Match DisplayPreparationService and SoftwareImageViewport: window each
// source texel and look up its discrete display color BEFORE resampling.
vec3 displayColor(ivec2 pixel) {
    float rawVal = texelFetch(u_imageTex, pixel, 0).r * u_rawScale;
    if (u_highlightSat != 0 && !(isnan(rawVal) || isinf(rawVal))) {
        if (rawVal >= u_highlightHigh) return vec3(255, 64, 51) / 255.0;
        if (rawVal <= u_highlightLow) return vec3(38, 140, 255) / 255.0;
    }
    if (isnan(rawVal) || isinf(rawVal)) {
        int invalidGray = (u_invert != 0) ? 255 : 0;
        return texelFetch(u_lutTex, ivec2(invalidGray, 0), 0).rgb;
    }
    // Recover exact integer source code for normalized R8/R16; keep native float for R32F.
    float val = (u_isFloat != 0) ? rawVal : floor(clamp(rawVal, 0.0, 65535.0) + 0.5);
    float mapped = clamp((val - u_low) * u_invWidth, 0.0, 1.0);
    if (u_invGamma != 1.0 && mapped > 0.0 && mapped < 1.0)
        mapped = pow(mapped, u_invGamma);
    if (u_invert != 0) mapped = 1.0 - mapped;
    int gray = int(mapped * 255.0 + 0.5);
    return texelFetch(u_lutTex, ivec2(gray, 0), 0).rgb;
}

void main() {
    ivec2 size = textureSize(u_imageTex, 0);
    vec2 coord = v_uv * vec2(size);
    if (u_smooth == 0) {
        fragColor = vec4(displayColor(clamp(ivec2(coord), ivec2(0), size - 1)), 1.0);
        return;
    }
    vec2 pos = clamp(coord - 0.5, vec2(0.0), vec2(size - 1));
    ivec2 lo = ivec2(pos);
    ivec2 hi = min(lo + 1, size - 1);
    vec2 weight = fract(pos);
    vec3 first = displayColor(lo);
    if (weight == vec2(0.0)) {
        fragColor = vec4(first, 1.0);
        return;
    }
    vec3 top = mix(first, displayColor(ivec2(hi.x, lo.y)), weight.x);
    vec3 bottom = mix(displayColor(ivec2(lo.x, hi.y)), displayColor(hi), weight.x);
    fragColor = vec4(mix(top, bottom, weight.y), 1.0);
}
)GLSL";

constexpr const char *kIntFragmentShaderSrc = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 fragColor;

uniform isampler2D u_imageTex;
uniform int u_smooth;
uniform sampler2D u_lutTex;
uniform int u_lowInt;
uniform float u_lowFrac;
uniform float u_invWidth;
uniform float u_invGamma;
uniform int u_invert;
uniform int u_highlightSat;
uniform int u_highlightLowInt;
uniform int u_highlightHighInt;

vec3 displayColor(ivec2 pixel) {
    int rawInt = texelFetch(u_imageTex, pixel, 0).r;
    if (u_highlightSat != 0) {
        if (rawInt >= u_highlightHighInt) return vec3(255, 64, 51) / 255.0;
        if (rawInt <= u_highlightLowInt) return vec3(38, 140, 255) / 255.0;
    }
    // Subtract in 32-bit signed/unsigned-safe arithmetic to preserve full Int32 precision on narrow windows.
    uint a = uint(rawInt) ^ 0x80000000u;
    uint b = uint(u_lowInt) ^ 0x80000000u;
    float diff = (a >= b) ? float(a - b) : -float(b - a);
    float mapped = clamp((diff - u_lowFrac) * u_invWidth, 0.0, 1.0);
    if (u_invGamma != 1.0 && mapped > 0.0 && mapped < 1.0)
        mapped = pow(mapped, u_invGamma);
    if (u_invert != 0) mapped = 1.0 - mapped;
    int gray = int(mapped * 255.0 + 0.5);
    return texelFetch(u_lutTex, ivec2(gray, 0), 0).rgb;
}

void main() {
    ivec2 size = textureSize(u_imageTex, 0);
    vec2 coord = v_uv * vec2(size);
    if (u_smooth == 0) {
        fragColor = vec4(displayColor(clamp(ivec2(coord), ivec2(0), size - 1)), 1.0);
        return;
    }
    vec2 pos = clamp(coord - 0.5, vec2(0.0), vec2(size - 1));
    ivec2 lo = ivec2(pos);
    ivec2 hi = min(lo + 1, size - 1);
    vec2 weight = fract(pos);
    vec3 first = displayColor(lo);
    if (weight == vec2(0.0)) {
        fragColor = vec4(first, 1.0);
        return;
    }
    vec3 top = mix(first, displayColor(ivec2(hi.x, lo.y)), weight.x);
    vec3 bottom = mix(displayColor(ivec2(lo.x, hi.y)), displayColor(hi), weight.x);
    fragColor = vec4(mix(top, bottom, weight.y), 1.0);
}
)GLSL";

constexpr const char *kUintFragmentShaderSrc = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 fragColor;

uniform usampler2D u_imageTex;
uniform int u_smooth;
uniform sampler2D u_lutTex;
uniform uint u_lowUint;
uniform float u_lowFrac;
uniform float u_invWidth;
uniform float u_invGamma;
uniform int u_invert;
uniform int u_highlightSat;
uniform uint u_highlightLowUint;
uniform uint u_highlightHighUint;

vec3 displayColor(ivec2 pixel) {
    uint rawUint = texelFetch(u_imageTex, pixel, 0).r;
    if (u_highlightSat != 0) {
        if (rawUint >= u_highlightHighUint) return vec3(255, 64, 51) / 255.0;
        if (rawUint <= u_highlightLowUint) return vec3(38, 140, 255) / 255.0;
    }
    // Subtract in 32-bit unsigned arithmetic to preserve exact UInt32 precision near 4e9!
    float diff = (rawUint >= u_lowUint) ? float(rawUint - u_lowUint) : -float(u_lowUint - rawUint);
    float mapped = clamp((diff - u_lowFrac) * u_invWidth, 0.0, 1.0);
    if (u_invGamma != 1.0 && mapped > 0.0 && mapped < 1.0)
        mapped = pow(mapped, u_invGamma);
    if (u_invert != 0) mapped = 1.0 - mapped;
    int gray = int(mapped * 255.0 + 0.5);
    return texelFetch(u_lutTex, ivec2(gray, 0), 0).rgb;
}

void main() {
    ivec2 size = textureSize(u_imageTex, 0);
    vec2 coord = v_uv * vec2(size);
    if (u_smooth == 0) {
        fragColor = vec4(displayColor(clamp(ivec2(coord), ivec2(0), size - 1)), 1.0);
        return;
    }
    vec2 pos = clamp(coord - 0.5, vec2(0.0), vec2(size - 1));
    ivec2 lo = ivec2(pos);
    ivec2 hi = min(lo + 1, size - 1);
    vec2 weight = fract(pos);
    vec3 first = displayColor(lo);
    if (weight == vec2(0.0)) {
        fragColor = vec4(first, 1.0);
        return;
    }
    vec3 top = mix(first, displayColor(ivec2(hi.x, lo.y)), weight.x);
    vec3 bottom = mix(displayColor(ivec2(lo.x, hi.y)), displayColor(hi), weight.x);
    fragColor = vec4(mix(top, bottom, weight.y), 1.0);
}
)GLSL";

constexpr const char *kOverlayVertexShaderSrc = R"GLSL(
#version 330 core
layout(location = 0) in vec2 a_pos;
out vec2 v_uv;
void main() {
    vec2 p = a_pos * 2.0 - 1.0;
    gl_Position = vec4(p.x, -p.y, 0.0, 1.0);
    v_uv = a_pos;
}
)GLSL";

constexpr const char *kOverlayFragmentShaderSrc = R"GLSL(
#version 330 core
in vec2 v_uv;
out vec4 fragColor;
uniform sampler2D u_overlayTex;
void main() {
    fragColor = texture(u_overlayTex, v_uv);
}
)GLSL";

} // namespace

OpenGLImageViewport::OpenGLImageViewport(QWidget *parent)
    : QOpenGLWidget(parent) {
    setObjectName(QStringLiteral("OpenGLImageViewport"));
    setAttribute(Qt::WA_TransparentForMouseEvents, true);
    setFocusPolicy(Qt::NoFocus);
    setUpdateBehavior(QOpenGLWidget::NoPartialUpdate);
    ViewportRenderSettings::registerViewport(this);
}

OpenGLImageViewport::~OpenGLImageViewport() {
    disconnect(contextDestroyConn_);
    ViewportRenderSettings::unregisterViewport(this);
    if (isValid() && context()) {
        makeCurrent();
        cleanupGlResources();
        doneCurrent();
    } else {
        cleanupGlResources();
    }
}

void OpenGLImageViewport::setSourceBuffer(const imaging::ImageBuffer &buffer) {
    sourceBuffer_ = buffer;
    if (buffer.isNull()) {
        uploadedBufferId_ = 0;
        allocatedTexBytes_ = 0;
        ViewportRenderSettings::notifyViewportTextureBytes(this, 0, isVisible());
    }
}

void OpenGLImageViewport::setRenderParams(const ViewportRenderParams &params) {
    params_ = params;
}

void OpenGLImageViewport::setOverlayPainter(OverlayPaintFn fn) {
    overlayPainter_ = std::move(fn);
}

void OpenGLImageViewport::requestRepaint() {
    update();
}

void OpenGLImageViewport::releaseGpuResources() {
    if (!glInitialized_) return;
    if (isValid() && context()) {
        QOpenGLContext *prevCtx = QOpenGLContext::currentContext();
        QSurface *prevSurface = prevCtx ? prevCtx->surface() : nullptr;
        makeCurrent();
        if (imageTex_ != 0) {
            glBindTexture(GL_TEXTURE_2D, imageTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, 1, 1, 0, GL_RED, GL_UNSIGNED_BYTE, nullptr);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        if (overlayTex_ != 0) {
            glBindTexture(GL_TEXTURE_2D, overlayTex_);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
            glBindTexture(GL_TEXTURE_2D, 0);
        }
        for (GLuint pbo : pbos_) {
            if (pbo != 0) {
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                glBufferData(GL_PIXEL_UNPACK_BUFFER, 0, nullptr, GL_STREAM_DRAW);
            }
        }
        for (GLuint pbo : overlayPbos_) {
            if (pbo != 0) {
                glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
                glBufferData(GL_PIXEL_UNPACK_BUFFER, 0, nullptr, GL_STREAM_DRAW);
            }
        }
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        overlayTexW_ = 0;
        overlayTexH_ = 0;
        uploadedOverlayRev_ = 0;
        uploadedBufferId_ = 0;
        uploadedWidth_ = 0;
        uploadedHeight_ = 0;
        uploadedFormat_ = imaging::PixelFormat::Invalid;
        allocatedTexBytes_ = 0;
        doneCurrent();
        if (prevCtx && prevSurface && prevCtx != context()) {
            prevCtx->makeCurrent(prevSurface);
        }
    }
    ViewportRenderSettings::notifyViewportTextureBytes(this, 0, isVisible());
}

void OpenGLImageViewport::notifyFailure(const QString &reason) {
    failed_ = true;
    if (notifiedFailure_) return;
    notifiedFailure_ = true;
    ct::logging::warn("viewport", "OpenGL 3.3 unavailable, falling back to CPU: {}",
                      reason.toStdString());
    QMetaObject::invokeMethod(
        this,
        [this, reason]() { emit backendUnavailable(reason); },
        Qt::QueuedConnection);
}

void OpenGLImageViewport::cleanupGlResources() {
    if (glInitialized_ && QOpenGLContext::currentContext() == context() && context() != nullptr) {
        program_.reset();
        programInt_.reset();
        programUint_.reset();
        overlayProgram_.reset();
        if (pbos_[0] != 0 || pbos_[1] != 0) {
            glDeleteBuffers(2, pbos_.data());
        }
        if (overlayPbos_[0] != 0 || overlayPbos_[1] != 0) {
            glDeleteBuffers(2, overlayPbos_.data());
        }
        if (vbo_ != 0) glDeleteBuffers(1, &vbo_);
        if (vao_ != 0) glDeleteVertexArrays(1, &vao_);
        if (imageTex_ != 0) glDeleteTextures(1, &imageTex_);
        if (lutTex_ != 0) glDeleteTextures(1, &lutTex_);
        if (overlayTex_ != 0) glDeleteTextures(1, &overlayTex_);
    } else {
        program_.reset();
        programInt_.reset();
        programUint_.reset();
        overlayProgram_.reset();
    }
    pbos_ = {0, 0};
    overlayPbos_ = {0, 0};
    overlayPboIndex_ = 0;
    vbo_ = 0;
    vao_ = 0;
    imageTex_ = 0;
    lutTex_ = 0;
    overlayTex_ = 0;
    glInitialized_ = false;
    uploadedBufferId_ = 0;
    uploadedWidth_ = 0;
    uploadedHeight_ = 0;
    uploadedFormat_ = imaging::PixelFormat::Invalid;
    uploadedLutValid_ = false;
    overlayTexW_ = 0;
    overlayTexH_ = 0;
    uploadedOverlayRev_ = 0;
    allocatedTexBytes_ = 0;
    ViewportRenderSettings::notifyViewportTextureBytes(this, 0, false);
}

void OpenGLImageViewport::initializeGL() {
    if (hasInitializedOnce_) {
        ++glContextResetCount_;
    }
    hasInitializedOnce_ = true;
    failed_ = false;

    if (!context() || !initializeOpenGLFunctions()) {
        notifyFailure(QStringLiteral("OpenGL 3.3 Core functions could not be initialized"));
        return;
    }

    const QSurfaceFormat fmt = context()->format();
    const int ver = fmt.majorVersion() * 10 + fmt.minorVersion();
    if (ver < 33) {
        notifyFailure(QStringLiteral("OpenGL version %1.%2 < 3.3")
                          .arg(fmt.majorVersion())
                          .arg(fmt.minorVersion()));
        return;
    }

    disconnect(contextDestroyConn_);
    QOpenGLContext *boundCtx = context();
    contextDestroyConn_ = connect(
        boundCtx, &QOpenGLContext::aboutToBeDestroyed, this,
        [this, boundCtx]() {
            if (context() == boundCtx && boundCtx) {
                makeCurrent();
                cleanupGlResources();
                doneCurrent();
            }
        },
        Qt::DirectConnection);

    const char *rendererStr = reinterpret_cast<const char *>(glGetString(GL_RENDERER));
    glRendererLabel_ = rendererStr
                           ? QStringLiteral("OpenGL %1.%2 (%3)")
                                 .arg(fmt.majorVersion())
                                 .arg(fmt.minorVersion())
                                 .arg(QString::fromUtf8(rendererStr))
                           : QStringLiteral("OpenGL %1.%2").arg(fmt.majorVersion()).arg(fmt.minorVersion());

    GLint maxTex = 0;
    glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTex);
    maxTextureSize_ = std::max(1024, static_cast<int>(maxTex));

    auto compileProg = [&](const char *fragSrc, ShaderLocs &locs, const char *label) -> std::unique_ptr<QOpenGLShaderProgram> {
        auto prog = std::make_unique<QOpenGLShaderProgram>();
        if (!prog->addShaderFromSourceCode(QOpenGLShader::Vertex, kVertexShaderSrc) ||
            !prog->addShaderFromSourceCode(QOpenGLShader::Fragment, fragSrc) ||
            !prog->link()) {
            notifyFailure(QStringLiteral("%1 shader compilation/link failed: %2")
                              .arg(QString::fromLatin1(label), prog->log()));
            return {};
        }
        locs.ndcRect = prog->uniformLocation("u_ndcRect");
        locs.smooth = prog->uniformLocation("u_smooth");
        locs.imageTex = prog->uniformLocation("u_imageTex");
        locs.lutTex = prog->uniformLocation("u_lutTex");
        locs.rawScale = prog->uniformLocation("u_rawScale");
        locs.isFloat = prog->uniformLocation("u_isFloat");
        locs.low = prog->uniformLocation("u_low");
        locs.lowInt = prog->uniformLocation("u_lowInt");
        locs.lowUint = prog->uniformLocation("u_lowUint");
        locs.lowFrac = prog->uniformLocation("u_lowFrac");
        locs.invWidth = prog->uniformLocation("u_invWidth");
        locs.invGamma = prog->uniformLocation("u_invGamma");
        locs.invert = prog->uniformLocation("u_invert");
        locs.highlightSat = prog->uniformLocation("u_highlightSat");
        locs.highlightLow = prog->uniformLocation("u_highlightLow");
        locs.highlightHigh = prog->uniformLocation("u_highlightHigh");
        locs.highlightLowInt = prog->uniformLocation("u_highlightLowInt");
        locs.highlightHighInt = prog->uniformLocation("u_highlightHighInt");
        locs.highlightLowUint = prog->uniformLocation("u_highlightLowUint");
        locs.highlightHighUint = prog->uniformLocation("u_highlightHighUint");
        return prog;
    };

    program_ = compileProg(kFragmentShaderSrc, locFloat_, "Float");
    programInt_ = compileProg(kIntFragmentShaderSrc, locInt_, "Int");
    programUint_ = compileProg(kUintFragmentShaderSrc, locUint_, "Uint");
    if (!program_ || !programInt_ || !programUint_) {
        program_.reset();
        programInt_.reset();
        programUint_.reset();
        return;
    }

    overlayProgram_ = std::make_unique<QOpenGLShaderProgram>();
    if (!overlayProgram_->addShaderFromSourceCode(QOpenGLShader::Vertex, kOverlayVertexShaderSrc) ||
        !overlayProgram_->addShaderFromSourceCode(QOpenGLShader::Fragment, kOverlayFragmentShaderSrc) ||
        !overlayProgram_->link()) {
        notifyFailure(QStringLiteral("Overlay shader link failed: %1").arg(overlayProgram_->log()));
        program_.reset();
        overlayProgram_.reset();
        return;
    }
    locOverlayTex_ = overlayProgram_->uniformLocation("u_overlayTex");

    static constexpr GLfloat kQuadVerts[] = {
        0.0f, 0.0f,
        1.0f, 0.0f,
        0.0f, 1.0f,
        1.0f, 1.0f
    };

    glGenVertexArrays(1, &vao_);
    glBindVertexArray(vao_);
    glGenBuffers(1, &vbo_);
    glBindBuffer(GL_ARRAY_BUFFER, vbo_);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kQuadVerts), kQuadVerts, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 2 * sizeof(GLfloat), nullptr);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    glBindVertexArray(0);

    glGenBuffers(2, pbos_.data());
    glGenBuffers(2, overlayPbos_.data());
    glGenTextures(1, &imageTex_);
    glBindTexture(GL_TEXTURE_2D, imageTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenTextures(1, &lutTex_);
    glBindTexture(GL_TEXTURE_2D, lutTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    glGenTextures(1, &overlayTex_);
    glBindTexture(GL_TEXTURE_2D, overlayTex_);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    uploadedBufferId_ = 0;
    uploadedWidth_ = 0;
    uploadedHeight_ = 0;
    uploadedFormat_ = imaging::PixelFormat::Invalid;
    uploadedLutValid_ = false;
    overlayTexW_ = 0;
    overlayTexH_ = 0;
    uploadedOverlayRev_ = 0;
    glInitialized_ = true;
}

void OpenGLImageViewport::resizeGL(int, int) {}

void OpenGLImageViewport::uploadLutTextureIfNeeded() {
    if (!glInitialized_ || lutTex_ == 0) return;
    if (uploadedLutValid_ && uploadedLutKind_ == params_.pseudocolor) return;

    const auto &table = pseudocolorLutTable(params_.pseudocolor);
    std::array<std::uint8_t, 256 * 4> rgba{};
    for (int i = 0; i < 256; ++i) {
        const QRgb c = table[static_cast<std::size_t>(i)];
        const std::size_t base = static_cast<std::size_t>(i) * 4;
        rgba[base + 0] = static_cast<std::uint8_t>(qRed(c));
        rgba[base + 1] = static_cast<std::uint8_t>(qGreen(c));
        rgba[base + 2] = static_cast<std::uint8_t>(qBlue(c));
        rgba[base + 3] = 255;
    }

    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, lutTex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 256, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    uploadedLutKind_ = params_.pseudocolor;
    uploadedLutValid_ = true;
}

bool OpenGLImageViewport::uploadSourceTextureIfNeeded() {
    if (!glInitialized_ || imageTex_ == 0 || sourceBuffer_.isNull()) return false;
    if (uploadedBufferId_ == sourceBuffer_.bufferId()) return true;

    const int w = sourceBuffer_.width();
    const int h = sourceBuffer_.height();
    const auto fmt = sourceBuffer_.format();
    if (w <= 0 || h <= 0 || w > maxTextureSize_ || h > maxTextureSize_) {
        notifyFailure(QStringLiteral("Image dimensions %1x%2 exceed GL_MAX_TEXTURE_SIZE (%3)")
                          .arg(w)
                          .arg(h)
                          .arg(maxTextureSize_));
        return false;
    }

    GLint internalFmt = GL_R16;
    GLenum srcFmt = GL_RED;
    GLenum srcType = GL_UNSIGNED_SHORT;
    std::size_t bpp = 2;
    switch (fmt) {
    case imaging::PixelFormat::Gray8:
        internalFmt = GL_R8;
        srcFmt = GL_RED;
        srcType = GL_UNSIGNED_BYTE;
        bpp = 1;
        break;
    case imaging::PixelFormat::Gray16:
        internalFmt = GL_R16;
        srcFmt = GL_RED;
        srcType = GL_UNSIGNED_SHORT;
        bpp = 2;
        break;
    case imaging::PixelFormat::Float32:
        internalFmt = GL_R32F;
        srcFmt = GL_RED;
        srcType = GL_FLOAT;
        bpp = 4;
        break;
    case imaging::PixelFormat::Int8:
        internalFmt = GL_R8I;
        srcFmt = GL_RED_INTEGER;
        srcType = GL_BYTE;
        bpp = 1;
        break;
    case imaging::PixelFormat::Int16:
        internalFmt = GL_R16I;
        srcFmt = GL_RED_INTEGER;
        srcType = GL_SHORT;
        bpp = 2;
        break;
    case imaging::PixelFormat::Int24:
    case imaging::PixelFormat::Int32:
        internalFmt = GL_R32I;
        srcFmt = GL_RED_INTEGER;
        srcType = GL_INT;
        bpp = 4;
        break;
    case imaging::PixelFormat::UInt24:
    case imaging::PixelFormat::UInt32:
        internalFmt = GL_R32UI;
        srcFmt = GL_RED_INTEGER;
        srcType = GL_UNSIGNED_INT;
        bpp = 4;
        break;
    case imaging::PixelFormat::Invalid:
        return false;
    }

    const std::size_t tightRowBytes = static_cast<std::size_t>(w) * bpp;
    const std::size_t totalBytes = tightRowBytes * static_cast<std::size_t>(h);

    if (pbos_[0] == 0 && pbos_[1] == 0) {
        glGenBuffers(2, pbos_.data());
    }
    pboIndex_ = 1 - pboIndex_;
    const GLuint pbo = pbos_[static_cast<std::size_t>(pboIndex_)];
    bool pboUploaded = false;
    std::vector<std::uint8_t> cpuPackedFallback;
    if (pbo != 0) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(totalBytes), nullptr, GL_STREAM_DRAW);
        void *mapped = glMapBufferRange(
            GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(totalBytes),
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        if (mapped) {
            auto *dst = static_cast<std::uint8_t *>(mapped);
            if (sourceBuffer_.strideBytes() == tightRowBytes && sourceBuffer_.rawBytes() != nullptr) {
                std::memcpy(dst, sourceBuffer_.rawBytes(), totalBytes);
            } else {
                for (int y = 0; y < h; ++y) {
                    const auto *src = sourceBuffer_.constRowPtr(y);
                    if (src) {
                        std::memcpy(dst + static_cast<std::size_t>(y) * tightRowBytes, src, tightRowBytes);
                    }
                }
            }
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            pboUploaded = true;
        } else {
            cpuPackedFallback.resize(totalBytes);
            for (int y = 0; y < h; ++y) {
                const auto *src = sourceBuffer_.constRowPtr(y);
                if (src) {
                    std::memcpy(cpuPackedFallback.data() + static_cast<std::size_t>(y) * tightRowBytes, src, tightRowBytes);
                }
            }
            glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(totalBytes), cpuPackedFallback.data());
            pboUploaded = true;
        }
    } else {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
        if (sourceBuffer_.strideBytes() != tightRowBytes) {
            cpuPackedFallback.resize(totalBytes);
            for (int y = 0; y < h; ++y) {
                const auto *src = sourceBuffer_.constRowPtr(y);
                if (src) {
                    std::memcpy(cpuPackedFallback.data() + static_cast<std::size_t>(y) * tightRowBytes, src, tightRowBytes);
                }
            }
        }
    }
    const void *fallbackPtr = !cpuPackedFallback.empty()
                                  ? static_cast<const void *>(cpuPackedFallback.data())
                                  : static_cast<const void *>(sourceBuffer_.rawBytes());

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, imageTex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    const bool allocNew = (uploadedWidth_ != w || uploadedHeight_ != h || uploadedFormat_ != fmt);
    if (allocNew) {
        glTexImage2D(GL_TEXTURE_2D, 0, internalFmt, w, h, 0, srcFmt, srcType,
                     pboUploaded ? nullptr : fallbackPtr);
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, srcFmt, srcType,
                        pboUploaded ? nullptr : fallbackPtr);
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    uploadedBufferId_ = sourceBuffer_.bufferId();
    uploadedWidth_ = w;
    uploadedHeight_ = h;
    uploadedFormat_ = fmt;
    allocatedTexBytes_ = totalBytes;
    ++textureUploadCount_;
    ViewportRenderSettings::notifyViewportTextureBytes(this, allocatedTexBytes_, isVisible());
    return true;
}

void OpenGLImageViewport::uploadOverlayTextureIfNeeded(int fbW, int fbH, qreal dpr) {
    if (!glInitialized_ || overlayTex_ == 0 || fbW <= 0 || fbH <= 0) return;
    const bool hasImg = !sourceBuffer_.isNull();
    const bool dirty = (uploadedOverlayRev_ != params_.overlayRevision) ||
                       (overlayTexW_ != fbW) ||
                       (overlayTexH_ != fbH) ||
                       (uploadedOverlayTargetRect_ != params_.targetRect) ||
                       (uploadedOverlayShowDefect_ != params_.showDefectOverlay) ||
                       (uploadedOverlayHasImage_ != hasImg);
    if (!dirty) return;

    if (overlayImage_.size() != QSize(fbW, fbH) ||
        overlayImage_.format() != QImage::Format_RGBA8888_Premultiplied) {
        overlayImage_ = QImage(fbW, fbH, QImage::Format_RGBA8888_Premultiplied);
    }
    overlayImage_.setDevicePixelRatio(dpr > 0.0 ? dpr : 1.0);
    overlayImage_.fill(Qt::transparent);

    {
        QPainter p(&overlayImage_);
        p.setRenderHints(QPainter::Antialiasing | QPainter::TextAntialiasing |
                             QPainter::SmoothPixmapTransform,
                         true);
        if (hasImg && !params_.targetRect.isEmpty()) {
            if (params_.showDefectOverlay && !params_.defectOverlayRgba.isNull()) {
                p.setRenderHint(QPainter::SmoothPixmapTransform, params_.smoothFiltering);
                p.drawImage(params_.targetRect, params_.defectOverlayRgba);
            }
            p.setPen(QPen(QColor(255, 255, 255, 32), 1));
            p.drawRect(params_.targetRect.adjusted(-0.5, -0.5, 0.5, 0.5));
        }
        if (overlayPainter_) {
            overlayPainter_(p, size());
        }
    }

    const std::size_t tightRowBytes = static_cast<std::size_t>(fbW) * 4;
    const std::size_t totalBytes = tightRowBytes * static_cast<std::size_t>(fbH);

    if (overlayPbos_[0] == 0 && overlayPbos_[1] == 0) {
        glGenBuffers(2, overlayPbos_.data());
    }
    overlayPboIndex_ = 1 - overlayPboIndex_;
    const GLuint pbo = overlayPbos_[static_cast<std::size_t>(overlayPboIndex_)];
    bool pboUploaded = false;
    if (pbo != 0 && totalBytes > 0) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, pbo);
        glBufferData(GL_PIXEL_UNPACK_BUFFER, static_cast<GLsizeiptr>(totalBytes),
                     nullptr, GL_STREAM_DRAW);
        void *mapped = glMapBufferRange(
            GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(totalBytes),
            GL_MAP_WRITE_BIT | GL_MAP_INVALIDATE_BUFFER_BIT);
        if (mapped) {
            auto *dst = static_cast<std::uint8_t *>(mapped);
            if (static_cast<std::size_t>(overlayImage_.bytesPerLine()) == tightRowBytes) {
                std::memcpy(dst, overlayImage_.constBits(), totalBytes);
            } else {
                for (int y = 0; y < fbH; ++y) {
                    std::memcpy(dst + static_cast<std::size_t>(y) * tightRowBytes,
                                overlayImage_.constScanLine(y), tightRowBytes);
                }
            }
            glUnmapBuffer(GL_PIXEL_UNPACK_BUFFER);
            pboUploaded = true;
        } else if (static_cast<std::size_t>(overlayImage_.bytesPerLine()) == tightRowBytes) {
            glBufferSubData(GL_PIXEL_UNPACK_BUFFER, 0, static_cast<GLsizeiptr>(totalBytes),
                            overlayImage_.constBits());
            pboUploaded = true;
        }
    }
    if (!pboUploaded) {
        glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    }

    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, overlayTex_);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);
    glPixelStorei(GL_UNPACK_SKIP_ROWS, 0);
    glPixelStorei(GL_UNPACK_SKIP_PIXELS, 0);
    if (overlayTexW_ != fbW || overlayTexH_ != fbH) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, fbW, fbH, 0,
                     GL_RGBA, GL_UNSIGNED_BYTE,
                     pboUploaded ? nullptr : static_cast<const void *>(overlayImage_.constBits()));
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, fbW, fbH,
                        GL_RGBA, GL_UNSIGNED_BYTE,
                        pboUploaded ? nullptr : static_cast<const void *>(overlayImage_.constBits()));
    }
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);

    overlayTexW_ = fbW;
    overlayTexH_ = fbH;
    uploadedOverlayRev_ = params_.overlayRevision;
    uploadedOverlayTargetRect_ = params_.targetRect;
    uploadedOverlayShowDefect_ = params_.showDefectOverlay;
    uploadedOverlayHasImage_ = hasImg;
}

void OpenGLImageViewport::paintGL() {
    if (failed_ || !glInitialized_ || !program_) {
        return;
    }

    const qreal dpr = devicePixelRatioF();
    const int fbW = std::max(1, qRound(width() * dpr));
    const int fbH = std::max(1, qRound(height() * dpr));
    glViewport(0, 0, fbW, fbH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_CULL_FACE);
    glDisable(GL_BLEND);

    const QColor &bg = params_.canvasBackground;
    glClearColor(bg.redF(), bg.greenF(), bg.blueF(), 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);

    if (!sourceBuffer_.isNull() && !params_.targetRect.isEmpty() && width() > 0 && height() > 0) {
        uploadLutTextureIfNeeded();
        if (uploadSourceTextureIfNeeded()) {
            const qreal wLogical = static_cast<qreal>(width());
            const qreal hLogical = static_cast<qreal>(height());
            const float x0 = static_cast<float>((params_.targetRect.left() / wLogical) * 2.0 - 1.0);
            const float x1 = static_cast<float>((params_.targetRect.right() / wLogical) * 2.0 - 1.0);
            const float yTop = static_cast<float>(1.0 - (params_.targetRect.top() / hLogical) * 2.0);
            const float yBot = static_cast<float>(1.0 - (params_.targetRect.bottom() / hLogical) * 2.0);

            const auto fmt = sourceBuffer_.format();
            const bool isSignedInt = (fmt == imaging::PixelFormat::Int8 || fmt == imaging::PixelFormat::Int16 ||
                                      fmt == imaging::PixelFormat::Int24 || fmt == imaging::PixelFormat::Int32);
            const bool isUnsignedInt = (fmt == imaging::PixelFormat::UInt24 || fmt == imaging::PixelFormat::UInt32);
            QOpenGLShaderProgram *activeProg = isSignedInt     ? programInt_.get()
                                               : isUnsignedInt ? programUint_.get()
                                                               : program_.get();
            const ShaderLocs &locs = isSignedInt     ? locInt_
                                     : isUnsignedInt ? locUint_
                                                     : locFloat_;

            const double widthSafe = std::max(fmt == imaging::PixelFormat::Float32 ? 1e-9 : 1.0, params_.width);
            const double lowD = params_.center - widthSafe * 0.5;
            const float invWidth = static_cast<float>(1.0 / widthSafe);
            const float invGamma = static_cast<float>(1.0 / std::max(0.05, params_.gamma));

            activeProg->bind();
            activeProg->setUniformValue(locs.ndcRect, x0, yTop, x1, yBot);
            activeProg->setUniformValue(locs.imageTex, 0);
            activeProg->setUniformValue(locs.smooth, params_.smoothFiltering ? 1 : 0);
            activeProg->setUniformValue(locs.lutTex, 1);
            if (isSignedInt) {
                const double clampedLo = std::clamp(std::floor(lowD),
                                                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                                                    static_cast<double>(std::numeric_limits<std::int32_t>::max()));
                const auto loInt = static_cast<GLint>(clampedLo);
                const float loFrac = static_cast<float>(lowD - static_cast<double>(loInt));
                activeProg->setUniformValue(locs.lowInt, loInt);
                activeProg->setUniformValue(locs.lowFrac, loFrac);
            } else if (isUnsignedInt) {
                const double clampedLo = std::clamp(std::floor(lowD), 0.0,
                                                    static_cast<double>(std::numeric_limits<std::uint32_t>::max()));
                const auto loUint = static_cast<GLuint>(clampedLo);
                const float loFrac = static_cast<float>(lowD - static_cast<double>(loUint));
                glUniform1ui(locs.lowUint, loUint);
                activeProg->setUniformValue(locs.lowFrac, loFrac);
            } else {
                float rawScale = 65535.0f;
                int isFloatFlag = 0;
                if (fmt == imaging::PixelFormat::Gray8) {
                    rawScale = 255.0f;
                } else if (fmt == imaging::PixelFormat::Float32) {
                    rawScale = 1.0f;
                    isFloatFlag = 1;
                }
                activeProg->setUniformValue(locs.rawScale, rawScale);
                activeProg->setUniformValue(locs.isFloat, isFloatFlag);
                activeProg->setUniformValue(locs.low, static_cast<float>(lowD));
            }
            activeProg->setUniformValue(locs.invWidth, invWidth);
            activeProg->setUniformValue(locs.invGamma, invGamma);
            activeProg->setUniformValue(locs.invert, params_.invert ? 1 : 0);
            activeProg->setUniformValue(locs.highlightSat, params_.highlightSaturation ? 1 : 0);
            if (isSignedInt) {
                const auto loI = static_cast<GLint>(std::clamp(
                    std::floor(params_.highlightLow),
                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                    static_cast<double>(std::numeric_limits<std::int32_t>::max())));
                const auto hiI = static_cast<GLint>(std::clamp(
                    std::ceil(params_.highlightHigh),
                    static_cast<double>(std::numeric_limits<std::int32_t>::min()),
                    static_cast<double>(std::numeric_limits<std::int32_t>::max())));
                glUniform1i(locs.highlightLowInt, loI);
                glUniform1i(locs.highlightHighInt, hiI);
            } else if (isUnsignedInt) {
                const auto loU = static_cast<GLuint>(std::clamp(
                    std::floor(params_.highlightLow), 0.0,
                    static_cast<double>(std::numeric_limits<std::uint32_t>::max())));
                const auto hiU = static_cast<GLuint>(std::clamp(
                    std::ceil(params_.highlightHigh), 0.0,
                    static_cast<double>(std::numeric_limits<std::uint32_t>::max())));
                glUniform1ui(locs.highlightLowUint, loU);
                glUniform1ui(locs.highlightHighUint, hiU);
            } else {
                activeProg->setUniformValue(locs.highlightLow, static_cast<float>(params_.highlightLow));
                activeProg->setUniformValue(locs.highlightHigh, static_cast<float>(params_.highlightHigh));
            }

            glActiveTexture(GL_TEXTURE0);
            glBindTexture(GL_TEXTURE_2D, imageTex_);

            glActiveTexture(GL_TEXTURE1);
            glBindTexture(GL_TEXTURE_2D, lutTex_);

            glBindVertexArray(vao_);
            glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        }
    }

    uploadOverlayTextureIfNeeded(fbW, fbH, dpr);
    if (overlayProgram_ && overlayTex_ != 0 && overlayTexW_ > 0 && overlayTexH_ > 0) {
        glEnable(GL_BLEND);
        glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
        overlayProgram_->bind();
        overlayProgram_->setUniformValue(locOverlayTex_, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, overlayTex_);
        glBindVertexArray(vao_);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_BLEND);
    }

    glBindVertexArray(0);
    glUseProgram(0);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, 0);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, 0);
    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
}

void OpenGLImageViewport::showEvent(QShowEvent *event) {
    QOpenGLWidget::showEvent(event);
    ViewportRenderSettings::notifyViewportTextureBytes(this, allocatedTexBytes_, true);
}

void OpenGLImageViewport::hideEvent(QHideEvent *event) {
    QOpenGLWidget::hideEvent(event);
    ViewportRenderSettings::notifyViewportTextureBytes(this, allocatedTexBytes_, false);
}

QImage OpenGLImageViewport::captureRenderedFrame() {
    if (failed_) {
        return {};
    }
    return grabFramebuffer().convertToFormat(QImage::Format_RGBA8888);
}

} // namespace ct::ui
