#pragma once

// Unified CT dataset discovery (CBCT + Helical), metadata parsers (CTStudio output-geometry.json,
// geometry.json, angles.csv, .rvct 256B header, header.ini, report.json, TIFF/RAW),
// dark/flat caching with strict size/mtime invalidation, CBCT 4-angle orthogonal scouts,
// and resume-safe job signature verification. Widget-free (Qt6::Core + Qt6::Gui + ct_image_io).

#include "processing/helical/OfflineSlabLedger.h"
#include "processing/recon/ReconTypes.h"

#include <QJsonObject>

#include <QString>

#include <atomic>
#include <vector>

namespace ct::recon {

// Resolves the leaf projection directory and its associated metadata directory (parent dir when
// inputDir directly contains projection frames, or inputDir itself when frames live in a standard
// child subfolder such as Projections/ or Projection Data/). Shared by scanReconDataset() and
// verifyDatasetIdentityOnDisk() so directory & RAW-extension rules never diverge.
QString resolveProjectionDir(const QString &inputDir, bool forceRawBinary = false, QString *parentMetaDir = nullptr);

// Scans a dataset root or projection directory (automatically checks Projection Data/ and Projections/).
// Auto-infers ConeBeam vs Helical modality based on pitch/turns metadata.
// When `forceRawBinary` is true, scans arbitrary/extensionless binary frames as RawBinary.
ReconDatasetInfo scanReconDataset(const QString &directory, bool forceRawBinary = false);

// Parses angles from CSV (supports "Index,AngleDeg" header or single-column degree list).
bool loadAnglesCsv(const QString &csvPath, std::vector<double> *outAnglesDeg, QString *error = nullptr);

// Loads a single detector image (for external dark/flat field) as row-major float32 (detRows x detCols).
bool loadDetectorFieldFile(const QString &path,
                           int expectedRows,
                           int expectedCols,
                           int rawHeaderBytes,
                           bool rawBigEndian,
                           std::vector<float> *outPixels,
                           QString *error = nullptr,
                           RawProjectionPixelType rawPixelType = RawProjectionPixelType::Float32,
                           bool forceRawBinary = false);

// Validates that airField has exact size detRows*detCols and darkField is empty or exact size detRows*detCols.
bool validateDarkFlatFields(const ReconGeometry &geom,
                            const std::vector<float> &darkField,
                            const std::vector<float> &airField,
                            QString *error = nullptr);

struct DarkFlatCacheKey {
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

    DarkFieldMode darkMode = DarkFieldMode::None;
    QString darkExternalPath;
    qint64 darkExternalSize = -1;
    qint64 darkExternalMtimeMs = -1;
    double darkFixedValue = 0.0;

    AirFieldMode airMode = AirFieldMode::AutoPureAirPlane;
    int airFrameStart = 0;
    int airFrameEnd = 0;
    QString airExternalPath;
    qint64 airExternalSize = -1;
    qint64 airExternalMtimeMs = -1;
    double airFixedValue = 0.0;

    bool operator==(const DarkFlatCacheKey &o) const noexcept;
    bool operator!=(const DarkFlatCacheKey &o) const noexcept { return !(*this == o); }
};

struct DarkFlatCache {
    DarkFlatCacheKey key;
    std::vector<float> darkPixels; // Empty when DarkFieldMode::None
    std::vector<float> airPixels;
    QString summary;

    void clear() {
        key = {};
        darkPixels.clear();
        airPixels.clear();
        summary.clear();
    }
};

DarkFlatCacheKey makeDarkFlatCacheKey(const ReconDatasetInfo &info, const ReconGeometry &geom);

// Reuses cached dark/flat fields when cache key and detector dimensions match; otherwise recomputes.
bool ensureDarkFlatFields(const ReconDatasetInfo &info,
                          const ReconGeometry &geom,
                          DarkFlatCache *cache,
                          QString *error = nullptr,
                          bool *wasRecomputed = nullptr);

// Builds 4-angle dual-overlay orthogonal scouts (0+180 deg Y-Z, 90+270 deg X-Z) for circular/short-scan CBCT.
OrthogonalScoutResult buildCbctOrthogonalScouts(const ReconDatasetInfo &info,
                                                const ReconGeometry &geom,
                                                const std::vector<float> &darkField,
                                                const std::vector<float> &airField,
                                                const std::atomic<bool> *cancelFlag = nullptr);

// Computes deterministic SHA-256 digest of all ordered projection files & mappings.
// Optionally returns per-frame {byteSize, sha256} records in the same single read pass.
QString computeOrderedProjectionContentDigest(const ReconDatasetInfo &info,
                                              const ReconGeometry &geom,
                                              bool *outAllReadable = nullptr,
                                              std::vector<helical::CommittedSliceRecord> *outFrameRecords = nullptr);

// Computes deterministic SHA-256 job signature covering source, modality, backend, full geometry,
// angle table, COR, ROI, dark/flat digests, artifact pipeline options, and output bit-depth/window.
QString computeUnifiedReconJobSignature(const ReconDatasetInfo &info,
                                        const ReconGeometry &geom,
                                        const ReconRoiBox &roi,
                                        const std::vector<float> &darkField,
                                        const std::vector<float> &airField,
                                        const ReconExportOptions &exportOpts,
                                        const QString &resolvedBackendName);

// Verifies resume compatibility BEFORE touching recon_metadata.json.
bool verifyUnifiedResumeCompatibility(const QString &outputDir,
                                      const ReconDatasetInfo &info,
                                      const ReconGeometry &geom,
                                      const ReconRoiBox &roi,
                                      const std::vector<float> &darkField,
                                      const std::vector<float> &airField,
                                      const ReconExportOptions &exportOpts,
                                      const QString &resolvedBackendName,
                                      bool *hasMatchingMetadata,
                                      float *savedFloatMin,
                                      float *savedFloatMax,
                                      QString *error,
                                      helical::OfflineSlabLedger *outLedger = nullptr,
                                      QString *outContentDigest = nullptr,
                                      QString *outJobSignature = nullptr,
                                      std::vector<helical::CommittedSliceRecord> *outFrameRecords = nullptr);

// Builds unified metadata JSON root object (reusing optional precomputed digests to avoid redundant full reads).
QJsonObject buildUnifiedReconMetadataObject(const ReconDatasetInfo &info,
                                            const ReconGeometry &geom,
                                            const ReconRoiBox &roi,
                                            const std::vector<float> &darkField,
                                            const std::vector<float> &airField,
                                            const ReconExportOptions &exportOpts,
                                            const HardwareSchedule &schedule,
                                            const QString &resolvedBackendName,
                                            float usedFloatMin,
                                            float usedFloatMax,
                                            int totalSlices,
                                            const QString &precomputedContentDigest = {},
                                            const QString &precomputedJobSignature = {});

// Writes atomic recon_metadata.json describing unified geometry, modality, backend, artifacts, and signature.
bool writeUnifiedReconMetadataJson(const QString &path,
                                   const ReconDatasetInfo &info,
                                   const ReconGeometry &geom,
                                   const ReconRoiBox &roi,
                                   const std::vector<float> &darkField,
                                   const std::vector<float> &airField,
                                   const ReconExportOptions &exportOpts,
                                   const HardwareSchedule &schedule,
                                   const QString &resolvedBackendName,
                                   float usedFloatMin,
                                   float usedFloatMax,
                                   int totalSlices,
                                   QString *error = nullptr,
                                   const helical::OfflineSlabLedger *ledger = nullptr,
                                   const QString &precomputedContentDigest = {},
                                   const QString &precomputedJobSignature = {});

} // namespace ct::recon
