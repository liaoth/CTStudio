#pragma once

// Dataset discovery, .rvct / header.ini / geometry.json / report.json metadata parsing,
// projection loading, 2D air-field estimation, VG-style 0/90-deg orthogonal scout builder,
// and 16-bit/32-bit TIFF slice export. Widget-free (Qt6::Core + Qt6::Gui + ct_image_io).

#include "processing/helical/HelicalTypes.h"

#include <QString>

#include <atomic>
#include <vector>

namespace ct::helical {

// Scans a projection directory, detects format (.rvct / .tif / .tiff / raw),
// and auto-reads .rvct header, header.ini, geometry.json, and report.json if present.
DatasetScanInfo scanProjectionDataset(const QString &directory);

// Loads a single projection frame as row-major float32 (detRows x detCols).
// Applies report.json slope/intercept automatically if present in info.frameMappings.
bool loadProjectionFloat32(const DatasetScanInfo &info,
                           const HelicalGeometryParams &params,
                           int frameIndex,
                           std::vector<float> *outPixels,
                           QString *error = nullptr);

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

// Writes atomic recon_metadata.json describing full geometry, COR, ROI, and 16-bit mapping.
bool writeReconMetadataJson(const QString &path,
                            const DatasetScanInfo &info,
                            const HelicalGeometryParams &params,
                            const HelicalRoiBox &roi,
                            const HelicalExportOptions &exportOpts,
                            const HardwareSchedule &schedule,
                            float usedFloatMin,
                            float usedFloatMax,
                            int totalSlices,
                            QString *error = nullptr);

} // namespace ct::helical
