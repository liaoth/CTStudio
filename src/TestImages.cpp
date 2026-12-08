#include "TestImages.h"

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QFont>
#include <QImageReader>
#include <QPainter>
#include <QPen>
#include <QRgb>

#include <algorithm>
#include <cmath>

namespace ct::demo {
namespace {

QChar sampleLetter(int index) {
    const auto letter = QChar(static_cast<char16_t>('A' + (index % kSampleCount)));
    return letter;
}

quint8 clampByte(double value) {
    return static_cast<quint8>(std::clamp(std::lround(value), 0L, 255L));
}

void paintPattern(QImage &image, int index) {
    const double width = std::max(1, image.width() - 1);
    const double height = std::max(1, image.height() - 1);
    const double centreX = width * 0.5;
    const double centreY = height * 0.5;
    const double maxRadius = std::hypot(centreX, centreY);

    for (int y = 0; y < image.height(); ++y) {
        auto *line = reinterpret_cast<QRgb *>(image.scanLine(y));
        for (int x = 0; x < image.width(); ++x) {
            const double nx = x / width;
            const double ny = y / height;
            const double dx = x - centreX;
            const double dy = y - centreY;
            const double radius = std::hypot(dx, dy) / maxRadius;
            double value = 0.0;
            switch (index % kSampleCount) {
            case 0: {
                value = 22.0 + 175.0 * (1.0 - radius);
                const double ring = std::hypot(dx, dy);
                if (std::abs(ring - maxRadius * 0.42) < 16.0) {
                    value = 235.0;
                }
                break;
            }
            case 1:
                value = 128.0 + 105.0 * std::sin(radius * 28.0 - nx * 3.0);
                break;
            case 2:
                value = 18.0 + 200.0 * nx;
                if ((x / 64) % 2 == (y / 64) % 2) {
                    value += 20.0;
                }
                break;
            default:
                value = ((x / 48) % 2 == (y / 48) % 2) ? 210.0 : 32.0;
                value += 18.0 * std::sin(nx * 18.0 + ny * 12.0);
                if (std::abs(nx - ny) < 0.012) {
                    value = 245.0;
                }
                break;
            }
            const auto pixel = clampByte(value);
            line[x] = qRgb(pixel, pixel, pixel);
        }
    }
}

void paintOverlay(QImage &image, int index) {
    QPainter painter(&image);
    painter.setRenderHint(QPainter::Antialiasing, true);
    painter.setPen(QPen(QColor(0, 0, 0, 160), 4));
    painter.setFont(QFont(QStringLiteral("Microsoft YaHei UI"), 86,
                          QFont::Bold));
    painter.drawText(image.rect().adjusted(0, 24, 0, 0),
                     Qt::AlignHCenter | Qt::AlignTop,
                     sampleLetter(index));
    painter.setPen(QPen(QColor(235, 245, 255, 230), 2));
    painter.setFont(QFont(QStringLiteral("Microsoft YaHei UI"), 20,
                          QFont::DemiBold));
    painter.drawText(image.rect().adjusted(28, 0, -28, -28),
                     Qt::AlignLeft | Qt::AlignBottom,
                     QStringLiteral("CTStudio SAMPLE %1 · TEST PATTERN")
                         .arg(sampleLetter(index)));
    painter.setFont(QFont(QStringLiteral("Consolas"), 13));
    painter.drawText(image.rect().adjusted(28, 28, -28, 0),
                     Qt::AlignLeft | Qt::AlignTop,
                     QStringLiteral("%1 × %2 · Mono8 · demo")
                         .arg(image.width())
                         .arg(image.height()));
}

} // namespace

QString sampleTitle(int index) {
    return QCoreApplication::translate("CtStudio", "Image %1").arg(sampleLetter(index));
}

QString sampleFileName(int index) {
    return QStringLiteral("sample-%1.png").arg(sampleLetter(index));
}

QImage createSampleImage(int index, int width, int height) {
    QImage image(std::max(16, width), std::max(16, height),
                 QImage::Format_RGB32);
    image.fill(Qt::black);
    paintPattern(image, index);
    paintOverlay(image, index);
    return image;
}

QStringList ensureSampleImages(const QString &directory, QString *error) {
    if (directory.isEmpty()) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Sample image directory is empty");
        return {};
    }
    QDir dir(directory);
    if (!dir.exists() && !QDir().mkpath(directory)) {
        if (error) *error = QCoreApplication::translate("CtStudio", "Failed to create sample image directory: %1").arg(directory);
        return {};
    }
    QStringList paths;
    paths.reserve(kSampleCount);
    for (int index = 0; index < kSampleCount; ++index) {
        const QString path = dir.filePath(sampleFileName(index));
        const QFileInfo info(path);
        bool valid = info.exists() && info.size() > 0;
        if (valid) {
            QImageReader reader(path);
            valid = reader.size().isValid();
        }
        if (!valid) {
            const QImage image = createSampleImage(index).convertToFormat(
                QImage::Format_Grayscale8);
            if (!image.save(path, "PNG")) {
                if (error) {
                    *error = QCoreApplication::translate("CtStudio", "Failed to write sample image: %1").arg(path);
                }
                return {};
            }
        }
        paths.push_back(QFileInfo(path).absoluteFilePath());
    }
    return paths;
}

} // namespace ct::demo
