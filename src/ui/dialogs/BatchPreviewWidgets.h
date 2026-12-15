#pragma once

#include "i18n/TranslatorLoader.h"
#include "processing/BatchProcessing.h"

#include <QCoreApplication>
#include <QFutureWatcher>
#include <QImage>
#include <QPainter>
#include <QPromise>
#include <QThreadPool>
#include <QWidget>
#include <algorithm>
#include <array>
#include <cmath>
#include <memory>

namespace ct::detail {

inline QString translatedDynamic(const QString &value) {
    return value.isEmpty() ? value : QCoreApplication::translate("CtDynamic", value.toUtf8().constData());
}

inline QString batchText(const char *en, const char *zh) {
    return i18n::activeLocale().startsWith(QStringLiteral("zh")) ? QString::fromUtf8(zh) : QString::fromUtf8(en);
}

template <class Fn, class Done>
void runBackground(QObject *owner, Fn fn, Done done) {
    using Result = decltype(fn());
    auto *watcher = new QFutureWatcher<Result>(owner);
    QObject::connect(watcher, &QFutureWatcher<Result>::finished, owner, [watcher, done] {
        watcher->deleteLater();
        done(watcher->result());
    });
    auto p = std::make_shared<QPromise<Result>>();
    watcher->setFuture(p->future());
    QThreadPool::globalInstance()->start([fn = std::move(fn), p = std::move(p)]() mutable {
        p->start();
        p->addResult(fn());
        p->finish();
    });
}

class MiniHistogramWidget final : public QWidget {
    std::array<int, 256> bins{};
    double minVal = 0.0, maxVal = 1.0, low = 0.0, high = 1.0;
    bool valid = false;
  public:
    explicit MiniHistogramWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setMinimumHeight(56);
        setMaximumHeight(68);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
    }
    void setStats(const proc::ConversionPreviewStats &s) {
        bins = s.histogram;
        minVal = s.minVal;
        maxVal = s.maxVal;
        low = s.low;
        high = s.high;
        valid = s.ok && s.finitePixels > 0;
        update();
    }
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), palette().color(QPalette::Base));
        p.setPen(palette().color(QPalette::Mid));
        p.drawRect(rect().adjusted(0, 0, -1, -1));
        if (!valid) {
            p.setPen(palette().color(QPalette::PlaceholderText));
            p.drawText(rect().adjusted(6, 4, -6, -4), Qt::AlignCenter,
                       batchText("Click 'Analyze conversion' to preview histogram",
                                 "点击「转换预检」查看直方图与量化误差"));
            return;
        }
        int peak = 1;
        for (int b : bins) peak = std::max(peak, b);
        const QRect inner = rect().adjusted(4, 4, -4, -4);
        const double logPeak = std::log1p(double(peak));
        p.setPen(Qt::NoPen);
        p.setBrush(palette().color(QPalette::Highlight));
        for (int i = 0; i < 256; ++i) {
            if (bins[i] <= 0) continue;
            const double frac = logPeak > 0.0 ? std::log1p(double(bins[i])) / logPeak : 0.0;
            const int bh = std::max(1, int(std::round(frac * inner.height())));
            const int x0 = inner.left() + (i * inner.width()) / 256;
            const int x1 = inner.left() + ((i + 1) * inner.width()) / 256;
            p.drawRect(QRect(x0, inner.bottom() - bh + 1, std::max(1, x1 - x0), bh));
        }
        if (maxVal > minVal) {
            auto xFor = [&](double v) {
                const double n = std::clamp((v - minVal) / (maxVal - minVal), 0.0, 1.0);
                return inner.left() + int(std::round(n * inner.width()));
            };
            p.setPen(QPen(QColor(220, 80, 60), 1.5, Qt::DashLine));
            p.drawLine(xFor(low), inner.top(), xFor(low), inner.bottom());
            p.drawLine(xFor(high), inner.top(), xFor(high), inner.bottom());
        }
    }
};

class ScaledRgbPreviewWidget final : public QWidget {
    QImage image_;
  public:
    explicit ScaledRgbPreviewWidget(QWidget *parent = nullptr) : QWidget(parent) {
        setObjectName(QStringLiteral("BatchRgbPreviewWidget"));
        setMinimumSize(200, 200);
        setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Expanding);
    }
    void setImage(const QImage &img) {
        image_ = img;
        update();
    }
    const QImage &image() const { return image_; }
  protected:
    void paintEvent(QPaintEvent *) override {
        QPainter p(this);
        p.fillRect(rect(), palette().color(QPalette::Window));
        if (image_.isNull())
            return;
        const QSizeF imgSize(image_.size());
        if (imgSize.isEmpty())
            return;
        p.setRenderHint(QPainter::SmoothPixmapTransform, true);
        const QSizeF avail(rect().size());
        if (avail.isEmpty())
            return;
        const QSizeF fitted = imgSize.scaled(avail, Qt::KeepAspectRatio);
        const QRectF target(
            (avail.width() - fitted.width()) * 0.5,
            (avail.height() - fitted.height()) * 0.5,
            fitted.width(),
            fitted.height());
        p.drawImage(target, image_);
    }
};

} // namespace ct::detail
