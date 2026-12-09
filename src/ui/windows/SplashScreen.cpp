#include "ui/windows/SplashScreen.h"

#include "ui/theme/ThemeManager.h"
#include "AppSettings.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QFont>
#include <QFontMetrics>
#include <QGuiApplication>
#include <QPainter>
#include <QPalette>
#include <QScreen>

#include <algorithm>

namespace ct {
namespace {
constexpr int kSplashWidth = 520;
constexpr int kSplashHeight = 304;
} // namespace

SplashScreen::SplashScreen(const QString &versionText, QWidget *parent)
    : QWidget(parent, Qt::SplashScreen | Qt::FramelessWindowHint),
      versionText_(versionText),
      stageText_(QCoreApplication::translate("CtStudio", "Initializing workstation...")) {
    setObjectName(QStringLiteral("CTStudioSplashScreen"));
    setAttribute(Qt::WA_ShowWithoutActivating);
    setAutoFillBackground(true);
    const double scale = AppSettings::instance().fontScale() / 100.0;
    setFixedSize(qRound(kSplashWidth * scale), qRound(kSplashHeight * scale));

    const QColor surface = theme::tokens().surface;
    QPalette pal = palette();
    pal.setColor(QPalette::Window, surface);
    setPalette(pal);

    if (const QScreen *screen = QGuiApplication::primaryScreen()) {
        const QRect avail = screen->availableGeometry();
        move(avail.center() - QPoint(width() / 2, height() / 2));
    }
}

void SplashScreen::setProgress(int percent, const QString &stageText) {
    progress_ = std::clamp(percent, 0, 100);
    if (!stageText.isEmpty()) {
        stageText_ = stageText;
    }
    // Ensure initial native show/expose is processed before synchronous repaint
    // so the splash interior paints immediately instead of only showing a frame.
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
    repaint();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void SplashScreen::finish(QWidget *mainWindow, bool /*animate*/) {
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

    p.setWindow(0, 0, kSplashWidth, kSplashHeight);
    const auto &tok = theme::tokens();
    const QColor surface = tok.surface;
    const QColor footerBg = tok.background;
    const QColor border = tok.border;
    const QColor textPrimary = tok.text;
    const QColor textMuted = tok.secondaryText;
    const QColor accent = tok.accent;

    const QRectF bounds(0, 0, kSplashWidth, kSplashHeight);
    p.fillRect(bounds, surface);

    // Subtle footer band (VS 2026 clean structural split)
    const qreal footerH = 52.0;
    const QRectF footerRect(0, kSplashHeight - footerH, kSplashWidth, footerH);
    p.fillRect(footerRect, footerBg);
    p.setPen(QPen(border, 1.0));
    p.drawLine(QPointF(0, footerRect.top() + 0.5),
               QPointF(kSplashWidth, footerRect.top() + 0.5));

    // Left vertical brand accent stripe (4px crisp, flat, zero glow)
    p.fillRect(QRectF(0, 0, 4.0, kSplashHeight), accent);

    // Minimal geometric CT mark (flat precision square + crosshair ring)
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
    titleFont.setPointSizeF(tok.bodyPoint * 2.0);
    titleFont.setWeight(QFont::DemiBold);
    p.setFont(titleFont);
    p.setPen(textPrimary);
    const QRectF titleRect(leftX, 86.0, kSplashWidth - 72.0, 38.0);
    p.drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter, QStringLiteral("CTStudio"));

    // Version readout aligned inline
    const int titleW = QFontMetrics(titleFont).horizontalAdvance(QStringLiteral("CTStudio"));
    QFont verFont(QStringLiteral("Cascadia Mono"));
    verFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    verFont.setPointSizeF(tok.secondaryPoint);
    p.setFont(verFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX + titleW + 10.0, 96.0, 120.0, 24.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("v%1").arg(versionText_));

    // Clean subtitle
    QFont subFont(QStringLiteral("Segoe UI"));
    subFont.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    subFont.setPointSizeF(tok.bodyPoint);
    p.setFont(subFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX, 130.0, kSplashWidth - 72.0, 24.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QCoreApplication::translate("CtStudio", "Industrial X-ray & CT Acquisition and Analysis Workstation"));

    // Footer status text & percentage
    QFont stageFont(QStringLiteral("Segoe UI"));
    stageFont.setFamilies({QStringLiteral("Segoe UI"), QStringLiteral("Microsoft YaHei UI")});
    stageFont.setPointSizeF(tok.secondaryPoint);
    p.setFont(stageFont);
    p.setPen(textMuted);
    p.drawText(QRectF(leftX, footerRect.top() + 10.0, kSplashWidth - 120.0, 22.0),
               Qt::AlignLeft | Qt::AlignVCenter, stageText_);

    p.setFont(verFont);
    p.setPen(textMuted);
    p.drawText(QRectF(kSplashWidth - 96.0, footerRect.top() + 10.0, 64.0, 22.0),
               Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1%").arg(progress_));

    // Flat 3px bottom progress track & fill
    const QRectF track(4.0, kSplashHeight - 3.0, kSplashWidth - 4.0, 3.0);
    p.setPen(Qt::NoPen);
    p.setBrush(tok.border);
    p.drawRect(track);
    if (progress_ > 0) {
        const qreal fillW = std::max(6.0, track.width() * progress_ / 100.0);
        p.setBrush(accent);
        p.drawRect(QRectF(track.left(), track.top(), fillW, track.height()));
    }

    // Crisp single 1px outer border
    p.setPen(QPen(border, 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRect(QRectF(0.5, 0.5, kSplashWidth - 1.0, kSplashHeight - 1.0));
}

} // namespace ct
