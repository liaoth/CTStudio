#pragma once

// Widget-free raw binary projection file discovery, size verification, and multi-type
// endian-aware decoding (UInt8/UInt16/Int16/UInt32/Int32/Float32 + custom header offset).

#include "processing/helical/HelicalTypes.h"
#include "processing/helical/OfflineSlabLedger.h"

#include <QString>
#include <QStringList>

#include <vector>

namespace ct::helical {

// Returns true for standard raw binary projection extensions (.raw/.bin/.img/.dat/.proj/.his).
bool isKnownRawProjectionExtension(const QString &fileNameLower);

// Returns true for companion metadata/document/calibration files that must not be treated as RAW frames.
bool isIgnoredProjectionAuxFile(const QString &fileNameLower);

// Discovers raw binary frame files in `dirPath`, naturally sorted.
// When `forceRawBinary` is true, accepts arbitrary/extensionless binary files (selecting the dominant
// frame size when mixed sizes exist); otherwise scans known raw extensions only.
QStringList discoverRawFrameFiles(const QString &dirPath, bool forceRawBinary);

// Checks whether `path` is large enough for `headerBytes + detRows * detCols * sizeof(pixelType)`.
// Returns true when valid (and sets a concise note if trailing bytes exist); false when too small/invalid.
bool validateRawFrameFileSize(const QString &path,
                              int detRows,
                              int detCols,
                              int headerBytes,
                              RawProjectionPixelType pixelType,
                              qint64 *actualSizeOut = nullptr,
                              qint64 *expectedBytesOut = nullptr,
                              QString *messageOut = nullptr);

// Reads a single raw binary projection frame into row-major float32 (detRows * detCols).
// When expectedRecord is non-null, reads the full file once, verifies byteSize + SHA-256 against
// expectedRecord, and decodes directly from those verified bytes (zero TOCTOU).
bool readRawProjectionFrameFloat32(const QString &path,
                                   int detRows,
                                   int detCols,
                                   int headerBytes,
                                   RawProjectionPixelType pixelType,
                                   bool bigEndian,
                                   std::vector<float> *outPixels,
                                   QString *error = nullptr,
                                   const CommittedSliceRecord *expectedRecord = nullptr);

} // namespace ct::helical
