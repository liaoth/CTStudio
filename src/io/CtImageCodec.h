#pragma once

#include <QImage>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cstdint>

namespace ct::io {

enum class RawPixelType : int {
    UInt8 = 0,
    UInt16 = 1,
    Int16 = 2,
    Float32 = 3
};

struct RawImportOptions {
    int width = 1024;
    int height = 1024;
    RawPixelType pixelType = RawPixelType::UInt16;
    bool bigEndian = false;
    int headerBytes = 0;
    int sliceIndex = 0;
    double pixelSpacingMm = 0.0;
};

struct LoadedCtImage {
    QImage image;                    // Format_Grayscale8 or Format_Grayscale16
    QString formatDescription;       // e.g. "DICOM Mono16", "NIfTI Float32→16", "CTIMG Mono16"
    int validBits = 16;
    double pixelSpacingMm = 0.0;     // 0.0 if absent in file
    bool hasWindowPreset = false;
    double windowCenter = 0.0;
    double windowWidth = 0.0;
    bool hasGammaInvert = false;
    double gamma = 1.0;
    bool invert = false;
    int sliceCount = 1;
    int sliceIndex = 0;
    QJsonObject metadata;
};

struct SaveCtImgOptions {
    int validBits = 16;
    double pixelSpacingMm = 0.0;
    double windowCenter = 0.0;
    double windowWidth = 0.0;
    double gamma = 1.0;
    bool invert = false;
    QJsonObject sourceMeta;
};

// All recognized extensions (standard + common CT + custom .ctimg)
QStringList supportedImageExtensions();
QStringList supportedRawExtensions();
bool isSupportedImagePath(const QString &path);
bool isRawBinaryPath(const QString &path);

// Unified Windows native QFileDialog filter string
QString openImageDialogFilter();
QString saveImageDialogFilter();

// Unified loader (PNG/TIFF/32F-TIFF/BMP/JPEG/WEBP/PGM/DICOM/NIfTI/MetaImage/CTIMG)
bool loadCtImageFile(const QString &path,
                     LoadedCtImage *out,
                     QString *error = nullptr,
                     int sliceIndex = -1);

// Headless raw binary CT loader (.raw/.bin/.img/.vol or arbitrary binary file)
bool loadRawBinaryImage(const QString &path,
                        const RawImportOptions &opts,
                        LoadedCtImage *out,
                        QString *error = nullptr);

// CTStudio custom lossless format (.ctimg) writer with CRC32 verification
bool saveCtImgFile(const QString &path,
                   const QImage &image,
                   const SaveCtImgOptions &opts,
                   QString *error = nullptr);

} // namespace ct::io
