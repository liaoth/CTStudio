#pragma once

// Dataset discovery, .rvct / header.ini / geometry.json / report.json metadata parsing,
// projection loading, 2D air-field estimation, VG-style 0/90-deg orthogonal scout builder,
// and 16-bit/32-bit TIFF slice export. Widget-free (Qt6::Core + Qt6::Gui + ct_image_io).

#include "processing/helical/HelicalTypes.h"
#include "processing/helical/OfflineSlabLedger.h"

#include <QJsonObject>

#include <QString>

#include <atomic>
#include <vector>

namespace ct::helical {

// Scans a projection directory, detects format (.rvct / .tif / .tiff / raw),
// and auto-reads .rvct header, header.ini, geometry.json, and report.json if present.
// When `forceRawBinary` is true, scans arbitrary/extensionless binary frames as RawBinary.
DatasetScanInfo scanProjectionDataset(const QString &directory, bool forceRawBinary = false);

// Loads a single projection frame as row-major float32 (detRows x detCols).
// Applies report.json slope/intercept automatically if present in info.frameMappings.
bool loadProjectionFloat32(const DatasetScanInfo &info,
                           const HelicalGeometryParams &params,
                           int frameIndex,
                           std::vector<float> *outPixels,
                           QString *error = nullptr,
                           const CommittedSliceRecord *expectedFileRecord = nullptr);

// Estimates full-detector air field I0 (detRows x detCols float32) according to params.airMode.
bool estimateAirField(const DatasetScanInfo &info,
                      const HelicalGeometryParams &params,
                      std::vector<float> *outAirPlane,
                      QString *summaryOut = nullptr,
                      QString *error = nullptr);

// Builds VG-style full-height orthogonal helical scout radiograms:
//   front0Deg: 0-deg view (horizontal = X, vertical = Z)
//   side90Deg: 90-deg view (horizontal = Y, vertical = Z)
// Stitches central helical strips across all turns in <0.5s so tilted workpieces
// from bottom to top are 100% visible in both orthogonal angles.
OrthogonalScoutResult buildOrthogonalHelicalScouts(const DatasetScanInfo &info,
                                                   const HelicalGeometryParams &params,
                                                   const std::vector<float> &airField,
                                                   const std::atomic<bool> *cancelFlag = nullptr);

// Saves a reconstructed float32 slice as uncompressed 16-bit grayscale TIFF
// using global linear mapping [floatMin, floatMax] -> [0, 65535].
bool saveSliceTiffUInt16(const QString &path,
                         const float *pixels,
                         int width,
                         int height,
                         float floatMin,
                         float floatMax,
                         double voxelSizeMm,
                         QString *error = nullptr);

// Saves pre-quantized 16-bit grayscale pixels directly as uncompressed lossless TIFF.
bool saveSliceTiffUInt16Raw(const QString &path,
                            const std::uint16_t *pixels,
                            int width,
                            int height,
                            double voxelSizeMm,
                            QString *error = nullptr);

// Saves a reconstructed float32 slice as uncompressed 32-bit IEEE float TIFF.
bool saveSliceTiffFloat32(const QString &path,
                          const float *pixels,
                          int width,
                          int height,
                          double voxelSizeMm,
                          QString *error = nullptr);

// Validates that airField has exact length detRows * detCols.
bool validateAirFieldSize(const HelicalGeometryParams &params,
                          const std::vector<float> &airField,
                          QString *error = nullptr);

struct AirFieldCacheKey {
    bool valid = false;
    QString directory;
    ProjectionFormat format = ProjectionFormat::Auto;
    int frameCount = 0;
    int detRows = 0;
    int detCols = 0;
    int rawHeaderBytes = 256;
    RawProjectionPixelType rawPixelType = RawProjectionPixelType::Float32;
    bool rawBigEndian = false;
    bool forceRawBinary = false;
    AirFieldMode airMode = AirFieldMode::AutoPureAirPlane;
    int airFrameStart = 0;
    int airFrameEnd = 0;
    QString airExternalPath;
    qint64 airExternalSize = -1;
    qint64 airExternalMtimeMs = -1;
    double airFixedValue = 0.0;

    bool operator==(const AirFieldCacheKey &other) const noexcept;
    bool operator!=(const AirFieldCacheKey &other) const noexcept { return !(*this == other); }
};

struct AirFieldCache {
    AirFieldCacheKey key;
    std::vector<float> pixels;
    QString summary;

    void clear() {
        key = {};
        pixels.clear();
        summary.clear();
    }
};

AirFieldCacheKey makeAirFieldCacheKey(const DatasetScanInfo &info, const HelicalGeometryParams &params);

// Reuses cached air field when key & detector dimensions match; otherwise re-estimates via estimateAirField.
bool ensureAirField(const DatasetScanInfo &info,
                    const HelicalGeometryParams &params,
                    AirFieldCache *cache,
                    QString *error = nullptr,
                    bool *wasRecomputed = nullptr);

// Computes deterministic SHA-256 digest of all ordered projection files & mappings.
// Optionally returns per-frame {byteSize, sha256} records in the same single read pass.
QString computeHelicalProjectionContentDigest(const DatasetScanInfo &info,
                                              int totalFrames,
                                              bool *outAllReadable = nullptr,
                                              std::vector<CommittedSliceRecord> *outFrameRecords = nullptr);

// Computes deterministic SHA-256 job signature covering source data, geometry, air field, ROI, and export format.
QString computeReconJobSignature(const DatasetScanInfo &info,
                                 const HelicalGeometryParams &params,
                                 const HelicalRoiBox &roi,
                                 const std::vector<float> &airField,
                                 const HelicalExportOptions &exportOpts);

// Validates that an existing slice TIFF on disk has intact TIFF header, expected dimensions, bit depth, and size.
bool validateExistingSliceTiff(const QString &path, int expectedWidth, int expectedHeight, OutputBitDepth bitDepth);

// Verifies resume compatibility in outputDir BEFORE modifying recon_metadata.json.
// Returns false with an explanatory error if existing slices or metadata belong to a different job
// or lack committed slab ownership evidence. Optionally returns loaded ledger and precomputed digests.
bool verifyResumeCompatibility(const QString &outputDir,
                               const DatasetScanInfo &info,
                               const HelicalGeometryParams &params,
                               const HelicalRoiBox &roi,
                               const std::vector<float> &airField,
                               const HelicalExportOptions &exportOpts,
                               bool *hasMatchingMetadata,
                               float *savedFloatMin,
                               float *savedFloatMax,
                               QString *error,
                               OfflineSlabLedger *outLedger = nullptr,
                               QString *outContentDigest = nullptr,
                               QString *outJobSignature = nullptr,
                               std::vector<CommittedSliceRecord> *outFrameRecords = nullptr);

// Builds metadata JSON root object (reusing optional precomputed digests to avoid redundant full reads).
QJsonObject buildReconMetadataJsonObject(const DatasetScanInfo &info,
                                         const HelicalGeometryParams &params,
                                         const HelicalRoiBox &roi,
                                         const std::vector<float> &airField,
                                         const HelicalExportOptions &exportOpts,
                                         const HardwareSchedule &schedule,
                                         float usedFloatMin,
                                         float usedFloatMax,
                                         int totalSlices,
                                         const QString &precomputedContentDigest = {},
                                         const QString &precomputedJobSignature = {});

// Writes atomic recon_metadata.json describing full geometry, COR, ROI, job signature, and bit-depth mapping.
bool writeReconMetadataJson(const QString &path,
                            const DatasetScanInfo &info,
                            const HelicalGeometryParams &params,
                            const HelicalRoiBox &roi,
                            const std::vector<float> &airField,
                            const HelicalExportOptions &exportOpts,
                            const HardwareSchedule &schedule,
                            float usedFloatMin,
                            float usedFloatMax,
                            int totalSlices,
                            QString *error = nullptr,
                            const OfflineSlabLedger *ledger = nullptr,
                            const QString &precomputedContentDigest = {},
                            const QString &precomputedJobSignature = {});

} // namespace ct::helical
