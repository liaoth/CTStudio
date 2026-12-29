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

enum class ExpectedDatasetKind {
    Unconfirmed = 0,        // Newly created / unconfirmed row without a bound dataset kind
    ConfirmedNonV1 = 1,     // Explicitly confirmed non-v1 dataset (plain TIFF / RAW / RVCT; no scan_session.json)
    ConfirmedSessionV1 = 2  // Explicitly confirmed ctstudio-recon-session/v1 archive with (runId, scanSessionSha256)
};

struct SessionV1ExpectedIdentity {
    QString runId;
    QString scanSessionSha256;
    ExpectedDatasetKind kind = ExpectedDatasetKind::Unconfirmed;

    ExpectedDatasetKind effectiveKind() const noexcept {
        if (kind != ExpectedDatasetKind::Unconfirmed) return kind;
        if (!runId.trimmed().isEmpty() || !scanSessionSha256.trimmed().isEmpty()) {
            return ExpectedDatasetKind::ConfirmedSessionV1;
        }
        return ExpectedDatasetKind::Unconfirmed;
    }

    bool hasExpectation() const noexcept {
        return effectiveKind() != ExpectedDatasetKind::Unconfirmed;
    }
};

struct SessionV1ExportOutcome {
    ReconBatchResult batchResult;
    RoiValidReconCoverage coverage;
    QString coverageNote;
    bool archiveIdentityMismatch = false;
    double effectiveUCorPx = 0.0;
    double effectiveVCenterPx = 0.0;
    CorCenterSource centerSource = CorCenterSource::LockedManual;
    QString centerSourceText;
    int vCenterSearchCalls = 0;
    int corSearchCalls = 0;
};

// Verifies that the v1 archive currently on disk at sessionRootDir still matches the immutable
// (runId, scanSessionSha256) identity captured when the user loaded it. Allows live online frame
// appends to the SAME session while immediately rejecting swapped archives or modified headers.
bool verifySessionV1IdentityOnDisk(const QString &sessionRootDir,
                                   const SessionV1ExpectedIdentity &expectedIdentity,
                                   QString *outError = nullptr);

// Shared input-kind & identity guard across Studio (Preview / COR / Export) and Batch Queue.
// Uses the same directory + parent-directory scan_session.json probe rule as scanReconDataset():
//   - ConfirmedNonV1: fails immediately if scan_session.json (complete, aborted, or malformed) appears.
//   - ConfirmedSessionV1: fails if scan_session.json disappears, is unreadable, or changes (runId, sha256).
//   - Unconfirmed: allows proceeding to initial scan.
bool verifyDatasetIdentityOnDisk(const QString &inputDir,
                                 const QString &scanDir,
                                 const SessionV1ExpectedIdentity &expectedIdentity,
                                 QString *outError = nullptr);

bool verifyScannedDatasetV1Identity(const ReconDatasetInfo &scannedInfo,
                                    const SessionV1ExpectedIdentity &expectedIdentity,
                                    QString *outError = nullptr);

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
    const ProgressCallback &progressCb = nullptr,
    const SessionV1ExpectedIdentity &expectedIdentity = {});

// Executes a non-v1 backend volume export with pre-read, mid-run progress, and post-run dataset
// identity verification across both inputDir and resolved info.directory. If a v1 manifest
// (complete, aborted, or malformed) appears before or during multi-slab reconstruction, fails
// cleanly, rolls back freshly created TIFFs & recon_metadata.json, and emits 0 written slices.
ReconBatchResult reconstructNonV1VolumeWithIdentityGuard(
    IReconBackend &backend,
    const QString &inputDir,
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const ReconExportOptions &exportOpts,
    HardwareProfile profile,
    const HardwareOverrides &overrides,
    const SessionV1ExpectedIdentity &expectedIdentity,
    const std::atomic<bool> *cancelFlag = nullptr,
    const ProgressCallback &progressCb = nullptr,
    bool *outIdentityMismatch = nullptr);

// Preserves per-scan authoritative hardware geometry (measured TX offset, scan-kind offsetScan,
// and immutable v1 archive physical detector/trajectory fields) when applying shared Studio
// templates across mixed batch-queue rows.
void applySharedTemplatePreservingScanHardware(const ReconGeometry &sharedTemplate,
                                               const ReconDatasetInfo &targetProbe,
                                               ReconGeometry *dstGeom,
                                               bool preserveVoxelAndManualCenter = false);

} // namespace ct::recon
