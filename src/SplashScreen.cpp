#include "SplashScreen.h"

#include <QCoreApplication>
#include <QEventLoop>
#include <QGuiApplication>
#include <QLinearGradient>
#include <QPainter>
#include <QPainterPath>
#include <QPropertyAnimation>
#include <QRadialGradient>
#include <QScreen>

#include <algorithm>
#include <cmath>

namespace ct {
namespace {
constexpr int kCardWidth = 560;
constexpr int kCardHeight = 320;
constexpr int kShadowMargin = 16;
} // namespace

SplashScreen::SplashScreen(const QString &versionText, QWidget *parent)
    : QWidget(parent, Qt::SplashScreen | Qt::FramelessWindowHint |
                          Qt::WindowStaysOnTopHint),
      versionText_(versionText),
      stageText_(QStringLiteral("正在启动工作站…")) {
    setObjectName(QStringLiteral("CTStudioSplashScreen"));
    setAttribute(Qt::WA_TranslucentBackground);
    setAttribute(Qt::WA_ShowWithoutActivating);
    setFixedSize(kCardWidth + kShadowMargin * 2,
                 kCardHeight + kShadowMargin * 2);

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
    repaint();
    QCoreApplication::processEvents(QEventLoop::ExcludeUserInputEvents);
}

void SplashScreen::finish(QWidget *mainWindow, bool animate) {
    setProgress(100, QStringLiteral("工作区就绪"));
    if (mainWindow) {
        mainWindow->raise();
    }
    if (!animate) {
        close();
        return;
    }
    setWindowFlag(Qt::WindowStaysOnTopHint, true);
    auto *fade = new QPropertyAnimation(this, "windowOpacity", this);
    fade->setDuration(180);
    fade->setStartValue(1.0);
    fade->setEndValue(0.0);
    fade->setEasingCurve(QEasingCurve::OutCubic);
    connect(fade, &QPropertyAnimation::finished, this, &QWidget::close);
    fade->start(QAbstractAnimation::DeleteWhenStopped);
}

void SplashScreen::paintEvent(QPaintEvent *) {
    QPainter p(this);
    p.setRenderHint(QPainter::Antialiasing, true);
    p.setRenderHint(QPainter::TextAntialiasing, true);

    const QRectF card(kShadowMargin, kShadowMargin, kCardWidth, kCardHeight);
    const qreal radius = 12.0;

    // Soft layered elevation shadow around the floating card.
    for (int i = 0; i < 6; ++i) {
        const qreal spread = 1.5 + i * 2.2;
        const int alpha = std::max(4, 28 - i * 4);
        QPainterPath shadowPath;
        shadowPath.addRoundedRect(card.adjusted(-spread, -spread + 2.0, spread,
                                                spread + 4.0),
                                  radius + spread * 0.5, radius + spread * 0.5);
        p.fillPath(shadowPath, QColor(0, 0, 0, alpha));
    }

    // Clip card body.
    QPainterPath cardPath;
    cardPath.addRoundedRect(card, radius, radius);
    p.save();
    p.setClipPath(cardPath);

    // Base Precision Industrial Graphite surface gradient.
    QLinearGradient bg(card.topLeft(), card.bottomRight());
    bg.setColorAt(0.0, QColor(QStringLiteral("#141A26")));
    bg.setColorAt(0.55, QColor(QStringLiteral("#0F141E")));
    bg.setColorAt(1.0, QColor(QStringLiteral("#0B0F17")));
    p.fillRect(card, bg);

    // Subtle electric-blue atmospheric radial glow near the CT emblem.
    const QPointF emblemCenter(card.right() - 108.0, card.top() + 132.0);
    QRadialGradient glow(emblemCenter, 175.0);
    glow.setColorAt(0.0, QColor(79, 148, 255, 42));
    glow.setColorAt(0.5, QColor(56, 189, 248, 14));
    glow.setColorAt(1.0, QColor(15, 20, 30, 0));
    p.fillRect(card, glow);

    // Subtle technical grid pattern on the right half.
    p.setPen(QPen(QColor(148, 163, 184, 14), 1.0));
    for (qreal gx = card.left() + 28.0; gx < card.right(); gx += 28.0) {
        p.drawLine(QPointF(gx, card.top()), QPointF(gx, card.bottom()));
    }
    for (qreal gy = card.top() + 28.0; gy < card.bottom(); gy += 28.0) {
        p.drawLine(QPointF(card.left(), gy), QPointF(card.right(), gy));
    }

    // Top electric-blue precision accent hairline.
    QLinearGradient topBar(card.topLeft(), card.topRight());
    topBar.setColorAt(0.0, QColor(79, 148, 255, 220));
    topBar.setColorAt(0.45, QColor(56, 189, 248, 150));
    topBar.setColorAt(1.0, QColor(79, 148, 255, 20));
    p.fillRect(QRectF(card.left(), card.top(), card.width(), 2.0), topBar);

    // Vector CT Gantry / Calibration Ring Emblem on the right.
    p.save();
    p.translate(emblemCenter);
    p.setBrush(Qt::NoBrush);
    p.setPen(QPen(QColor(79, 148, 255, 38), 1.2));
    p.drawEllipse(QPointF(0, 0), 92.0, 92.0);
    p.setPen(QPen(QColor(148, 163, 184, 34), 1.0, Qt::DashLine));
    p.drawEllipse(QPointF(0, 0), 72.0, 72.0);
    p.setPen(QPen(QColor(79, 148, 255, 85), 1.5));
    p.drawEllipse(QPointF(0, 0), 50.0, 50.0);
    p.setPen(QPen(QColor(56, 189, 248, 120), 1.2));
    p.drawEllipse(QPointF(0, 0), 22.0, 22.0);

    // Calibration degree ticks on outer ring.
    for (int deg = 0; deg < 360; deg += 15) {
        const qreal rad = deg * 3.14159265358979323846 / 180.0;
        const bool major = (deg % 45 == 0);
        const qreal r0 = major ? 83.0 : 87.5;
        const qreal r1 = 92.0;
        p.setPen(QPen(major ? QColor(147, 197, 253, 120)
                            : QColor(148, 163, 184, 48),
                      major ? 1.4 : 1.0));
        p.drawLine(QPointF(std::cos(rad) * r0, std::sin(rad) * r0),
                   QPointF(std::cos(rad) * r1, std::sin(rad) * r1));
    }

    // Active illuminated CT scan arc synced with loading progress.
    QPen arcPen(QColor(79, 148, 255, 220), 3.0, Qt::SolidLine, Qt::RoundCap);
    p.setPen(arcPen);
    const int spanAngle = -static_cast<int>(std::max(18, progress_ * 360 / 100) * 16);
    p.drawArc(QRectF(-50.0, -50.0, 100.0, 100.0), 90 * 16, spanAngle);

    // Precision crosshair & focal point.
    p.setPen(QPen(QColor(148, 163, 184, 65), 1.0));
    p.drawLine(QPointF(-34, 0), QPointF(-8, 0));
    p.drawLine(QPointF(8, 0), QPointF(34, 0));
    p.drawLine(QPointF(0, -34), QPointF(0, -8));
    p.drawLine(QPointF(0, 8), QPointF(0, 34));
    p.setBrush(QColor(QStringLiteral("#38BDF8")));
    p.setPen(Qt::NoPen);
    p.drawEllipse(QPointF(0, 0), 3.2, 3.2);
    p.restore();

    // Left typography block.
    const qreal leftX = card.left() + 36.0;

    // Top badge pill.
    const QRectF pillRect(leftX, card.top() + 34.0, 196.0, 22.0);
    p.setBrush(QColor(79, 148, 255, 28));
    p.setPen(QPen(QColor(79, 148, 255, 88), 1.0));
    p.drawRoundedRect(pillRect, 11.0, 11.0);
    QFont badgeFont(QStringLiteral("Cascadia Mono"));
    badgeFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    badgeFont.setPointSizeF(8.0);
    badgeFont.setWeight(QFont::DemiBold);
    badgeFont.setLetterSpacing(QFont::PercentageSpacing, 108.0);
    p.setFont(badgeFont);
    p.setPen(QColor(QStringLiteral("#93C5FD")));
    p.drawText(pillRect, Qt::AlignCenter, QStringLiteral("INDUSTRIAL CT WORKSTATION"));

    // Main brand title.
    QFont titleFont;
    titleFont.setFamilies({QStringLiteral("Segoe UI Variable Display"),
                           QStringLiteral("Segoe UI"),
                           QStringLiteral("Microsoft YaHei UI")});
    titleFont.setPointSizeF(28.0);
    titleFont.setWeight(QFont::DemiBold);
    p.setFont(titleFont);
    p.setPen(QColor(QStringLiteral("#F8FAFC")));
    const QRectF titleRect(leftX, card.top() + 72.0, 280.0, 44.0);
    p.drawText(titleRect, Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("CTStudio"));

    // Version tag aligned next to brand title.
    QFont verFont;
    verFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    verFont.setPointSizeF(9.5);
    verFont.setWeight(QFont::Medium);
    p.setFont(verFont);
    p.setPen(QColor(QStringLiteral("#60A5FA")));
    const int titleWidth = QFontMetrics(titleFont).horizontalAdvance(QStringLiteral("CTStudio"));
    p.drawText(QRectF(leftX + titleWidth + 10.0, card.top() + 86.0, 90.0, 24.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("v%1").arg(versionText_));

    // Subtitle.
    QFont subFont;
    subFont.setFamilies({QStringLiteral("Segoe UI Variable Text"),
                         QStringLiteral("Microsoft YaHei UI"),
                         QStringLiteral("Segoe UI")});
    subFont.setPointSizeF(10.5);
    p.setFont(subFont);
    p.setPen(QColor(QStringLiteral("#94A3B8")));
    p.drawText(QRectF(leftX, card.top() + 124.0, 320.0, 26.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("精密工业 CT 影像分析与多视图停靠工作站"));

    // Technical specification tags.
    QFont specFont;
    specFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    specFont.setPointSizeF(8.5);
    p.setFont(specFont);
    p.setPen(QColor(QStringLiteral("#64748B")));
    p.drawText(QRectF(leftX, card.top() + 156.0, 330.0, 22.0),
               Qt::AlignLeft | Qt::AlignVCenter,
               QStringLiteral("16-bit Grayscale · Multi-Pane ADS · Precision UI"));

    // Footer divider line above progress zone.
    const qreal footerY = card.bottom() - 78.0;
    p.setPen(QPen(QColor(38, 46, 62, 180), 1.0));
    p.drawLine(QPointF(leftX, footerY), QPointF(card.right() - 36.0, footerY));

    // Stage label & percentage readout.
    QFont stageFont;
    stageFont.setFamilies({QStringLiteral("Segoe UI Variable Text"),
                           QStringLiteral("Microsoft YaHei UI"),
                           QStringLiteral("Segoe UI")});
    stageFont.setPointSizeF(9.5);
    p.setFont(stageFont);
    p.setPen(QColor(QStringLiteral("#CBD5E1")));
    p.drawText(QRectF(leftX, footerY + 14.0, card.width() - 130.0, 22.0),
               Qt::AlignLeft | Qt::AlignVCenter, stageText_);

    QFont pctFont;
    pctFont.setFamilies({QStringLiteral("Cascadia Mono"), QStringLiteral("Consolas")});
    pctFont.setPointSizeF(9.5);
    pctFont.setWeight(QFont::DemiBold);
    p.setFont(pctFont);
    p.setPen(QColor(QStringLiteral("#93C5FD")));
    p.drawText(QRectF(card.right() - 92.0, footerY + 14.0, 56.0, 22.0),
               Qt::AlignRight | Qt::AlignVCenter,
               QStringLiteral("%1%").arg(progress_));

    // Sleek 4px progress bar track + electric-blue gradient fill.
    const QRectF track(leftX, footerY + 44.0, card.width() - 72.0, 4.0);
    p.setPen(Qt::NoPen);
    p.setBrush(QColor(QStringLiteral("#1E2738")));
    p.drawRoundedRect(track, 2.0, 2.0);

    if (progress_ > 0) {
        const qreal fillW = std::max(8.0, track.width() * progress_ / 100.0);
        const QRectF fillRect(track.left(), track.top(), fillW, track.height());
        QLinearGradient barGrad(fillRect.topLeft(), fillRect.topRight());
        barGrad.setColorAt(0.0, QColor(QStringLiteral("#2563EB")));
        barGrad.setColorAt(0.7, QColor(QStringLiteral("#4F94FF")));
        barGrad.setColorAt(1.0, QColor(QStringLiteral("#38BDF8")));
        p.setBrush(barGrad);
        p.drawRoundedRect(fillRect, 2.0, 2.0);
    }

    p.restore();

    // Crisp 1px card border.
    p.setPen(QPen(QColor(QStringLiteral("#2A3548")), 1.0));
    p.setBrush(Qt::NoBrush);
    p.drawRoundedRect(card.adjusted(0.5, 0.5, -0.5, -0.5), radius, radius);
}

} // namespace ct
