#pragma once

// High-level native helical Katsevich CT reconstruction engine:
//   - Single-slice preview (GPU fused CUDA + multi-threaded CPU fallback)
//   - Two-stage one-click COR calibration (projection coarse + GPU multi-COR sharpness sweep)
//   - Hardware-adaptive multi-GPU / multi-threaded slab streaming full-volume 16-bit TIFF export
//   - Redacted DiagnosticRegistry provider integration
// Strictly widget-free (Qt6::Core + Qt6::Gui + ct_image_io).

#include "processing/helical/HelicalTypes.h"
#include "processing/helical/OfflineSlabLedger.h"

#include <atomic>
#include <vector>

namespace ct::helical {

// Reconstructs a single slice at zMm inside roi ([xMin, xMax] x [yMin, yMax]).
// When expectedFrameRecords is non-null, bypasses preview cache and verifies every consumed frame.
ReconSliceResult reconstructSingleSlice(const DatasetScanInfo &info,
                                        const HelicalGeometryParams &params,
                                        const HelicalRoiBox &roi,
                                        const std::vector<float> &airField,
                                        double zMm,
                                        HardwareProfile profile,
                                        const std::atomic<bool> *cancelFlag = nullptr,
                                        const ProgressCallback &progressCb = nullptr,
                                        const std::vector<CommittedSliceRecord> *expectedFrameRecords = nullptr);

// Two-stage accurate COR calibration:
//   Stage 1: Fast projection-domain coarse estimate (~0.2s) if enabled
//   Stage 2: Native GPU (or CPU) multi-COR single-slice reconstruction sweep
//            (coarse -> fine), scoring edge gradient energy & TV, returning
//            clickable zoomed candidate preview tiles + optimal sub-pixel COR.
CorSearchResult calibrateCorTwoStage(const DatasetScanInfo &info,
                                     const HelicalGeometryParams &params,
                                     const HelicalRoiBox &roi,
                                     const std::vector<float> &airField,
                                     const CorSearchOptions &opts,
                                     HardwareProfile profile,
                                     const std::atomic<bool> *cancelFlag = nullptr,
                                     const ProgressCallback &progressCb = nullptr);

// Full-volume resumable slab streaming export (16-bit or 32-bit TIFF + recon_metadata.json).
// Dynamically schedules VRAM slab size, multi-GPU workers, async prefetch readers, and TIFF writers.
ReconBatchResult reconstructVolumeBatch(const DatasetScanInfo &info,
                                        const HelicalGeometryParams &params,
                                        const HelicalRoiBox &roi,
                                        const std::vector<float> &airField,
                                        const HelicalExportOptions &exportOpts,
                                        HardwareProfile profile,
                                        const HardwareOverrides &overrides = {},
                                        const std::atomic<bool> *cancelFlag = nullptr,
                                        const ProgressCallback &progressCb = nullptr);

// Registers the redacted helical reconstruction diagnostic snapshot provider with DiagnosticRegistry.
void registerHelicalDiagnosticProvider();

// Releases any cached projection frames held in RAM by single-slice preview / COR calibration.
void clearHelicalProjectionCache();

} // namespace ct::helical
