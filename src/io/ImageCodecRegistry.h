#pragma once
#include "io/CtImageCodec.h"
#include <functional>

namespace ct::io {
struct EncodedImage {
    ImageDataDescriptor geometry;
    QByteArray bytes; // tightly packed, little endian
    int depth = 1;
    int quality = 95;
    bool bigEndian = false;
    QString studyUid, seriesUid;
    int instance = 1;
};
class ImageCodecRegistry {
  public:
    static QStringList extensions();
    static bool supports(QString extension, RawPixelType type);
    static bool readTiff(const QString &path, LoadedCtImage *out, int slice);
    static bool write(const QString &path, const EncodedImage &image, QString &error);
    static QString uid();
};
} // namespace ct::io
