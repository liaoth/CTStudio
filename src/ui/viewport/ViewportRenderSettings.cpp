#include "ui/viewport/IImageViewportRenderer.h"
#include "ui/viewport/OpenGLImageViewport.h"
#include "ui/viewport/SoftwareImageViewport.h"

#include <QByteArray>
#include <QCoreApplication>
#include <QOpenGLContext>
#include <QSurface>
#include <QSurfaceFormat>

#include <algorithm>
#include <atomic>
#include <cstring>
#include <mutex>
#include <vector>

namespace ct::ui {
namespace {

std::atomic<bool> g_forceSoftwareRender{false};
std::atomic<std::size_t> g_vramBudgetBytes{ViewportRenderSettings::kDefaultVramBudgetBytes};

struct VramEntry {
    IImageViewportRenderer *viewport = nullptr;
    std::size_t bytes = 0;
    bool visible = true;
    std::uint64_t lastTouch = 0;
};

std::mutex g_vramMutex;
std::vector<VramEntry> g_vramEntries;
std::uint64_t g_vramTick = 0;

QRgb lerpStops(const std::vector<std::array<double, 4>> &stops, double t) noexcept {
    t = std::clamp(t, 0.0, 1.0);
    for (std::size_t i = 1; i < stops.size(); ++i) {
        if (t <= stops[i][0] || i + 1 == stops.size()) {
            const double t0 = stops[i - 1][0];
            const double t1 = stops[i][0];
            const double f = (t1 > t0) ? std::clamp((t - t0) / (t1 - t0), 0.0, 1.0) : 0.0;
            const int r = static_cast<int>(std::lround(stops[i - 1][1] + (stops[i][1] - stops[i - 1][1]) * f));
            const int g = static_cast<int>(std::lround(stops[i - 1][2] + (stops[i][2] - stops[i - 1][2]) * f));
            const int b = static_cast<int>(std::lround(stops[i - 1][3] + (stops[i][3] - stops[i - 1][3]) * f));
            return qRgb(std::clamp(r, 0, 255), std::clamp(g, 0, 255), std::clamp(b, 0, 255));
        }
    }
    return qRgb(255, 255, 255);
}

std::array<QRgb, 256> buildLut(PseudocolorLut lut) {
    std::array<QRgb, 256> table{};
    static const std::vector<std::array<double, 4>> kHotIron = {
        {0.00,   0,   0,   0},
        {0.35, 180,  15,  10},
        {0.70, 255, 165,  15},
        {1.00, 255, 255, 235}
    };
    static const std::vector<std::array<double, 4>> kViridis = {
        {0.00,  68,   1,  84},
        {0.25,  59,  82, 139},
        {0.50,  33, 145, 140},
        {0.75,  94, 201,  98},
        {1.00, 253, 231,  37}
    };
    static const std::vector<std::array<double, 4>> kRainbow = {
        {0.00,   0,  32, 180},
        {0.25,   0, 200, 240},
        {0.50,  40, 210,  70},
        {0.75, 250, 210,  25},
        {1.00, 235,  40,  40}
    };

    for (int i = 0; i < 256; ++i) {
        const double t = static_cast<double>(i) / 255.0;
        switch (lut) {
        case PseudocolorLut::HotIron:
            table[static_cast<std::size_t>(i)] = lerpStops(kHotIron, t);
            break;
        case PseudocolorLut::Viridis:
            table[static_cast<std::size_t>(i)] = lerpStops(kViridis, t);
            break;
        case PseudocolorLut::Rainbow:
            table[static_cast<std::size_t>(i)] = lerpStops(kRainbow, t);
            break;
        case PseudocolorLut::Grayscale:
        default:
            table[static_cast<std::size_t>(i)] = qRgb(i, i, i);
            break;
        }
    }
    return table;
}

} // namespace

const std::array<QRgb, 256> &pseudocolorLutTable(PseudocolorLut lut) noexcept {
    static const std::array<QRgb, 256> kGray = buildLut(PseudocolorLut::Grayscale);
    static const std::array<QRgb, 256> kHot = buildLut(PseudocolorLut::HotIron);
    static const std::array<QRgb, 256> kVir = buildLut(PseudocolorLut::Viridis);
    static const std::array<QRgb, 256> kRain = buildLut(PseudocolorLut::Rainbow);
    switch (lut) {
    case PseudocolorLut::HotIron: return kHot;
    case PseudocolorLut::Viridis: return kVir;
    case PseudocolorLut::Rainbow: return kRain;
    case PseudocolorLut::Grayscale:
    default: return kGray;
    }
}

void ViewportRenderSettings::configureApplicationOpenGL(int argc, char **argv) {
    const QByteArray env = qgetenv("CTSTUDIO_SOFTWARE_RENDER");
    bool software = (env == "1" || env.toLower() == "true");
    if (!software && argv && argc > 0) {
        for (int i = 1; i < argc; ++i) {
            if (argv[i] && std::strcmp(argv[i], "--software-render") == 0) {
                software = true;
                break;
            }
        }
    }
    if (software) {
        g_forceSoftwareRender.store(true, std::memory_order_release);
        return;
    }

    QCoreApplication::setAttribute(Qt::AA_ShareOpenGLContexts);

    QSurfaceFormat fmt;
    fmt.setRenderableType(QSurfaceFormat::OpenGL);
    fmt.setVersion(3, 3);
    fmt.setProfile(QSurfaceFormat::CoreProfile);
    fmt.setSwapBehavior(QSurfaceFormat::DoubleBuffer);
    fmt.setDepthBufferSize(0);
    fmt.setStencilBufferSize(8);
    QSurfaceFormat::setDefaultFormat(fmt);
}

void ViewportRenderSettings::setForceSoftwareRender(bool force) noexcept {
    g_forceSoftwareRender.store(force, std::memory_order_release);
}

bool ViewportRenderSettings::isForceSoftwareRender() noexcept {
    return g_forceSoftwareRender.load(std::memory_order_acquire);
}

void ViewportRenderSettings::setVramBudgetBytes(std::size_t bytes) noexcept {
    g_vramBudgetBytes.store(std::max<std::size_t>(bytes, 16ULL * 1024ULL * 1024ULL),
                            std::memory_order_release);
}

std::size_t ViewportRenderSettings::vramBudgetBytes() noexcept {
    return g_vramBudgetBytes.load(std::memory_order_acquire);
}

void ViewportRenderSettings::registerViewport(IImageViewportRenderer *viewport) {
    if (!viewport) return;
    std::lock_guard<std::mutex> lock(g_vramMutex);
    for (const auto &e : g_vramEntries) {
        if (e.viewport == viewport) return;
    }
    g_vramEntries.push_back({viewport, 0, true, ++g_vramTick});
}

void ViewportRenderSettings::unregisterViewport(IImageViewportRenderer *viewport) {
    if (!viewport) return;
    std::lock_guard<std::mutex> lock(g_vramMutex);
    g_vramEntries.erase(
        std::remove_if(g_vramEntries.begin(), g_vramEntries.end(),
                       [viewport](const VramEntry &e) { return e.viewport == viewport; }),
        g_vramEntries.end());
}

void ViewportRenderSettings::notifyViewportTextureBytes(IImageViewportRenderer *viewport,
                                                        std::size_t bytes,
                                                        bool visible) {
    if (!viewport) return;
    std::vector<IImageViewportRenderer *> toEvict;
    const std::size_t budget = g_vramBudgetBytes.load(std::memory_order_acquire);
    {
        std::lock_guard<std::mutex> lock(g_vramMutex);
        bool found = false;
        for (auto &e : g_vramEntries) {
            if (e.viewport == viewport) {
                e.bytes = bytes;
                e.visible = visible;
                e.lastTouch = ++g_vramTick;
                found = true;
                break;
            }
        }
        if (!found) {
            g_vramEntries.push_back({viewport, bytes, visible, ++g_vramTick});
        }

        std::size_t total = 0;
        for (const auto &e : g_vramEntries) total += e.bytes;
        if (total > budget) {
            std::vector<std::size_t> hiddenIndices;
            for (std::size_t i = 0; i < g_vramEntries.size(); ++i) {
                if (g_vramEntries[i].viewport != viewport &&
                    !g_vramEntries[i].visible &&
                    g_vramEntries[i].bytes > 0) {
                    hiddenIndices.push_back(i);
                }
            }
            std::sort(hiddenIndices.begin(), hiddenIndices.end(), [](std::size_t a, std::size_t b) {
                return g_vramEntries[a].lastTouch < g_vramEntries[b].lastTouch;
            });
            for (const std::size_t idx : hiddenIndices) {
                if (total <= budget) break;
                total -= g_vramEntries[idx].bytes;
                g_vramEntries[idx].bytes = 0;
                toEvict.push_back(g_vramEntries[idx].viewport);
            }
        }
    }
    if (!toEvict.empty()) {
        QOpenGLContext *prevCtx = QOpenGLContext::currentContext();
        QSurface *prevSurface = prevCtx ? prevCtx->surface() : nullptr;
        for (auto *victim : toEvict) {
            if (victim) victim->releaseGpuResources();
        }
        if (prevCtx && prevSurface && QOpenGLContext::currentContext() != prevCtx) {
            prevCtx->makeCurrent(prevSurface);
        }
    }
}

std::size_t ViewportRenderSettings::totalAllocatedVramBytes() noexcept {
    std::lock_guard<std::mutex> lock(g_vramMutex);
    std::size_t total = 0;
    for (const auto &e : g_vramEntries) total += e.bytes;
    return total;
}

std::unique_ptr<IImageViewportRenderer> createViewportRenderer(
    QWidget *parent,
    bool forceSoftware) {
    if (forceSoftware || ViewportRenderSettings::isForceSoftwareRender()) {
        return std::make_unique<SoftwareImageViewport>(parent);
    }
    return std::make_unique<OpenGLImageViewport>(parent);
}

} // namespace ct::ui
