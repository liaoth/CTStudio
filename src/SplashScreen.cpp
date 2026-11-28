#include "SplashScreen.h"

#include "Theme.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QPainter>
#include <QScreen>

#include <algorithm>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#include <dwmapi.h>
#endif

namespace ct {
namespace {
constexpr int kSplashWidth = 520;
constexpr int kSplashHeight = 304;

void applyNativeSplashFrame(QWidget *w, bool dark, const QColor &borderColor) {
#ifdef _WIN32
    if (!w) return;
    HWND hwnd = reinterpret_cast<HWND>(w->winId());
    if (!hwnd) return;
    const BOOL isDark = dark ? TRUE : FALSE;
    if (FAILED(::DwmSetWindowAttribute(hwnd, 20, &isDark, sizeof(isDark)))) {
        ::DwmSetWindowAttribute(hwnd, 19, &isDark, sizeof(isDark));
    }
    const DWORD corner = 2; // DWMWCP_ROUND (clean single native Windows 11 corner)
    ::DwmSetWindowAttribute(hwnd, 33, &corner, sizeof(corner));
    const COLORREF border = RGB(borderColor.red(), borderColor.green(), borderColor.blue());
    ::DwmSetWindowAttribute(hwnd, 34, &border, sizeof(border));
#else
    Q_UNUSED(w);
    Q_UNUSED(dark);
    Q_UNUSED(borderColor);
#endif
}
} // namespace

SplashScreen::SplashScreen(const QString &versionText, QWidget *parent)
    : QWidget(parent, Qt::SplashScreen | Qt::FramelessWindowHint),
      versionText_(versionText),
      stageText_(QStringLiteral("正在初始化工作站…")) {
    setObjectName(QStringLiteral("CTStudioSplashScreen"));
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAttribute(Qt::WA_OpaquePaintEvent);
    setFixedSize(kSplashWidth, kSplashHeight);

    if (const QScreen *screen = QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        move(avail.center() - QPoint(width() / 2, height() / 2));
    }
    const auto &tok = theme::tokens();
    applyNativeSplashFrame(this, theme::isDark(), tok.border);
}

void SplashScreen::setProgress(int percent, const QString &stageText) {
    progress_ = std::clamp(percent, 0, 100);
    if (!stageText.isEmpty()) {
        stageText_ = stageText;
    }
    repaint();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void SplashScreen::finish(QWidget *mainWindow, bool /*animate*/) {
    // Always close synchronously without mutating window flags or starting
    // delayed fade animations over the already-visible main window.
    progress_ = 100;
    hide();
    close();
    if (mainWindow) {
        mainWindow->raise();
    }
}

void SplashScreen::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    const bool dark = theme::isDark();
    const auto &tok = theme::tokens();
    const QColor surface = dark ? QColor(QStringLiteral("#1F1F1F"))
                                : QColor(QStringLiteral("#FFFFFF"));
    const QColor footerBg = dark ? QColor(QStringLiteral("#181818"))
                                 : QColor(QStringLiteral("#F3F3F3"));
    const QColor border = tok.border;
    const QColor textPrimary = tok.text;
    const QColor textMuted = tok.secondaryText;
    const QColor accent = tok.accent;

    const QRectF bounds(0, 0, width(), height());
    p.fillRect(bounds, surface);

    // Subtle footer band (VS 2026 clean structural split)
    const qreal footerH = 52.0;
    const QRectF footerRect(0, height() - footerH, width(), footerH);
    p.fillRect(footerRect, footerBg);
    p.setPen(QPen(border, 1.0));
    p.drawLine(QPointF(0, footerRect.top() + 0.5),
               QPointF(width(), footerRect.top() + 0.5));

    // Left vertical brand accent stripe (4px crisp, flat, zero glow)
    p.fillRect(QRectF(0, 0, 4.0, height()), accent);

    // Minimal geometric CT mark (flat precision squares + ring)
    const qreal leftX = 36.0;
    const QRectF markBox(leftX, 38.0, 32.0, 32.0);
    p.setPen(Qt::NoPen);
    p.setBrush(accent);
    p.drawRoundedRect(markBox, 4.0, 4.0);
    p.setPen(QPen(Qt::white, 1.8));
    p.setBrush(Qt::NoBrush);
    p.drawEllipse(markBox.center(), 9.0, 9.0);
    p.drawLine(QPointF(markBox.center().x() - 12.0, markBox.center().y()),
               QPointF(markBox.center().x() - 4.0, markBox.center().y()));
    p.drawLine(QPointF(markBox.center().x() + 4.0, markBox.center().y()),
               QPointF(markBox.center().x() + 12.0, markBox.center().y()));

    // Product title
    QFont titleFont(QStringLiteral("Segoe UI"));
    titleFont.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    titleFont.setPointSizeF(22.0);
    titleFont.setWeight(QFont::DemiBold);
    p.setFont(titleFont);
    p.setPen(textPrimary);
    const QRectF titleRect(leftX, 86.0, width() - 72.0, 38.0);
    p.drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("CTStudio"));

    // Version readout aligned inline
    const int titleW = QFontMetrics(titleFont).horizontalAdvance(QStringLiteral("CTStudio"));
    QFont verFont(QStringLiteral("Cascadia Mono"));
    verFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    verFont.setPointSizeF(9.0);
    p.setFont(verFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX + titleW + 10.0, 96.0, 120.0, 24.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("v%1").arg(versionText_));

    // Clean subtitle
    QFont subFont(QStringLiteral("Segoe UI"));
    subFont.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    subFont.setPointSizeF(9.5);
    p.setFont(subFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX, 130.0, width() - 72.0, 24.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("工业射线与 CT 影像采集分析工作站"));

    // Footer status text & percentage
    QFont stageFont(QStringLiteral("Segoe UI"));
    stageFont.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    stageFont.setPointSizeF(8.5);
    p.setFont(stageFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX, footerRect.top() + 10.0, width() - 120.0, 22.0),
               Qt::AlignLeft | Qt::AlignVCenter, stageText_);

    p.setFont(verFont);
    p.setPen(textMuted);
    p.drawText(QRectF(width() - 96.0, footerRect.top() + 10.0, 64.0, 22.0),
               Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1%").arg(progress_));

    // Flat 2px bottom progress track & fill
    const QRectF track(4.0, height() - 3.0, width() - 4.0, 3.0);
    p.setPen(Qt::NoPen);
    p.setBrush(dark ? QColor(QStringLiteral("#2D2D2D"))
                    : QColor(QStringLiteral("#E1DFDD")));
    p.drawRect(track);
    if (progress_ > 0) {
        const qreal fillW = std::max(6.0, track.width() * progress_ / 100.0);
        p.setBrush(accent);
        p.drawRect(QRectF(track.left(), track.top(), fillW, track.height()));
    }

    // Crisp single 1px outer border (for offscreen grab / non-DWM fallback)
    p.setPen(QPen(border, 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRectF(0.5, 0.5, width() - 1.0, height() - 1.0));
}

} // namespace ct
