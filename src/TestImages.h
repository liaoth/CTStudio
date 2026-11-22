#pragma once

// Deterministic demo images used for workspace acceptance and for the
// "打开示例图像" command. They are ordinary grayscale PNG files; no image
// processing or acquisition logic is involved.

#include <QImage>
#include <QString>
#include <QStringList>

namespace ct::demo {

inline constexpr int kSampleCount = 4;

QString sampleTitle(int index);
QString sampleFileName(int index);
QImage createSampleImage(int index, int width = 1280, int height = 960);

// Creates <directory>/sample-A.png ... sample-D.png if missing. Returns the
// four absolute file paths; on failure returns an empty list and fills error.
QStringList ensureSampleImages(const QString &directory, QString *error = nullptr);

} // namespace ct::demo
