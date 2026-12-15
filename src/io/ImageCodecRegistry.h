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
    bool deidentify = false;
    bool hasWindowPreset = false;
    double windowCenter = 0.0;
    double windowWidth = 0.0;
    QString modality;
    QString studyUid, seriesUid;
    int instance = 1;
};
class ImageCodecRegistry {
  public:
    static QStringList extensions();
    static bool supports(QString extension, RawPixelType type);
    static bool readTiff(const QString &path, LoadedCtImage *out, int slice);
    static bool readTiffEx(const QString &path,
                           LoadedCtImage *out,
                           int slice,
                           const QRect *partialRoi = nullptr,
                           bool skipDisplay = false,
                           bool computeStats = true,
                           bool *outRoiApplied = nullptr,
                           const QByteArray *prefetchedBytes = nullptr);
    static bool readDicomCompressed(const QString &path, LoadedCtImage *out, int slice, QString *error = nullptr);
    static bool readCompressedMetaImage(const QString &path, LoadedCtImage *out, int slice, QString *error = nullptr);
    static bool write(const QString &path, const EncodedImage &image, QString &error);
    static bool verifyHeader(const QString &path, const EncodedImage &expected, QString &error);
    static QString uid();
};
} // namespace ct::io
