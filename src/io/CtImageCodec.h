#pragma once

#include "ImageDataDescriptor.h"
#include <QImage>
#include <QJsonObject>
#include <QString>
#include <QStringList>

#include <cstdint>
#include <vector>

namespace ct::io {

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
    NativePlane native;
    QImage image;                    // Format_Grayscale8 or Format_Grayscale16
    QString formatDescription;       // e.g. "DICOM Mono16", "NIfTI Float32→16", "TIFF Mono16"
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

struct SaveLosslessTiffOptions {
    int validBits = 16;
    double pixelSpacingMm = 0.0;
    double windowCenter = 0.0;
    double windowWidth = 0.0;
    double gamma = 1.0;
    bool invert = false;
    QJsonObject sourceMeta;
};

struct RawDimensionCandidate {
    int width = 0;
    int height = 0;
    int slices = 1;
    int score = 0;
    QString source;
};

struct AutoRawDetectionResult {
    bool found = false;
    bool highConfidence = false;
    RawImportOptions options;
    QString summary;
};

// All recognized extensions (standard + common CT)
QStringList supportedImageExtensions();
QStringList supportedRawExtensions();
bool isSupportedImagePath(const QString &path);
bool isRawBinaryPath(const QString &path);
bool isCustomRawCandidatePath(const QString &path);

// Smart detection combining sibling/parent config.txt and header-embedded dimension
// heuristics with exact payload byte-size verification.
AutoRawDetectionResult detectCustomRawFormat(const QString &path,
                                             const RawImportOptions *hint = nullptr);

// Unified Windows native QFileDialog filter string
QString openImageDialogFilter();
QString saveImageDialogFilter();

struct ImageDecodeOptions {
    bool buildDisplayImage = true;
    bool computeStats = true;
    QRect roi;                                // Optional partial ROI decoded directly when fully contained
    const QByteArray *prefetchedBytes = nullptr; // Optional pre-read file bytes in memory

    // display() requires finite/min/max statistics for non-UInt8/UInt16 native planes.
    bool needsStats() const { return computeStats || buildDisplayImage; }

    static ImageDecodeOptions forBatch(const QRect &roi = {}, const QByteArray *prefetched = nullptr) {
        ImageDecodeOptions o;
        o.buildDisplayImage = false;
        o.computeStats = false;
        o.roi = roi;
        o.prefetchedBytes = prefetched;
        return o;
    }
};

// Unified loader (TIFF/32F-TIFF/PNG/BMP/JPEG/WEBP/PGM/DICOM/NIfTI/MetaImage)
bool loadCtImageFile(const QString &path,
                     LoadedCtImage *out,
                     QString *error = nullptr,
                     int sliceIndex = -1);

bool loadCtImageFile(const QString &path,
                     LoadedCtImage *out,
                     QString *error,
                     int sliceIndex,
                     const ImageDecodeOptions &options,
                     bool *outRoiApplied = nullptr);

// Headless raw binary / custom format CT loader
bool loadRawBinaryImage(const QString &path,
                        const RawImportOptions &opts,
                        LoadedCtImage *out,
                        QString *error = nullptr);

bool loadRawBinaryImage(const QString &path,
                        const RawImportOptions &opts,
                        LoadedCtImage *out,
                        QString *error,
                        const ImageDecodeOptions &options,
                        bool *outRoiApplied = nullptr);

// Guess plausible (width, height) pairs by prioritizing header bytes (binary pairs + ASCII text)
// and validating against payload byte count.
std::vector<RawDimensionCandidate> guessRawImageDimensions(
    const QString &path,
    int headerBytes,
    RawPixelType pixelType,
    bool bigEndian);

// Standard Baseline uncompressed lossless TIFF writer (8-bit or 16-bit grayscale)
// with standard XResolution/YResolution/ResolutionUnit and non-destructive ImageDescription JSON.
bool saveLosslessTiffFile(const QString &path,
                          const QImage &image,
                          const SaveLosslessTiffOptions &opts = {},
                          QString *error = nullptr);

} // namespace ct::io
