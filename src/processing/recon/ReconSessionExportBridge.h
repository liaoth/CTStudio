#pragma once

// Unified widget-free bridge ensuring ALL official volume exports of ctstudio-recon-session/v1
// archives (whether launched from Studio UI, Batch Queue, or CLI/tests, and regardless of
// ReconCenterPolicy) MUST go through CommittedStreamProjectionSource + IIncrementalReconSession::
// finalizeAndVerify(). Prevents any bypass of final manifest, per-frame SHA-256, pose trust,
// TX drift / SZ-DZ sync, stationCalibrated, effectiveAirI0, or TX/ROI coverage gates.

#include "processing/recon/ReconSessionTypes.h"
#include "processing/recon/ReconTypes.h"

#include <atomic>

namespace ct::recon {

struct SessionV1ExportOutcome {
    ReconBatchResult batchResult;
    double effectiveUCorPx = 0.0;
    double effectiveVCenterPx = 0.0;
    CorCenterSource centerSource = CorCenterSource::LockedManual;
    QString centerSourceText;
    int vCenterSearchCalls = 0;
    int corSearchCalls = 0;
};

// Executes official volume export for a ctstudio-recon-session/v1 archive via the standard
// session finalization pipeline (LeapIncrementalReconSession / HelicalIncrementalReconSession).
// Guarantees ZERO official slices and ZERO recon_metadata.json on any integrity/publish gate failure.
SessionV1ExportOutcome exportSessionV1OfficialVolume(
    const QString &sessionRootDir,
    const ReconGeometry &requestedGeom,
    const ReconRoiBox &roi,
    const ReconExportOptions &exportOpts,
    HardwareProfile hardwareProfile,
    const std::atomic<bool> *cancelFlag = nullptr,
    const ProgressCallback &progressCb = nullptr);

// Preserves per-scan authoritative hardware geometry (measured TX offset, scan-kind offsetScan,
// and immutable v1 archive physical detector/trajectory fields) when applying shared Studio
// templates across mixed batch-queue rows.
void applySharedTemplatePreservingScanHardware(const ReconGeometry &sharedTemplate,
                                               const ReconDatasetInfo &targetProbe,
                                               ReconGeometry *dstGeom,
                                               bool preserveVoxelAndManualCenter = false);

} // namespace ct::recon
