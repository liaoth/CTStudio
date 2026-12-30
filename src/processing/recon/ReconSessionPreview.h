#pragma once

// Authoritative widget-free single-slice preview for ctstudio-recon-session/v1 archives.
// Reuses the exact official session geometry, measured per-frame poses, Z reference convention
// (FirstFrame / Midpoint, Upward / Downward), intensity domain (LineIntegral / NormalizedTransmission /
// CorrectedCounts / RawCounts), and direct optical-center mapping. Caches decoded attenuation frames
// strictly isolated by (runId, rawSessionSha256, cacheIdentityToken) so same-path archive reloads
// can never serve stale frames while repeated previews of the same loaded archive reuse RAM.

#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconTypes.h"

#include <QString>

#include <atomic>
#include <cstddef>

namespace ct::recon {

struct SessionV1PreviewResult {
    ReconSliceResult slice;
    bool archiveIdentityMismatch = false;
    std::size_t previewCacheHits = 0;
    std::size_t totalProjectionReads = 0;
    QStringList deferredArtifacts;
};

// Releases all cached Session V1 preview projections immediately (e.g. on archive switch or dialog close).
void clearSessionV1PreviewCache();

// Current bytes held by the isolated Session V1 preview projection cache.
std::uint64_t sessionV1PreviewCacheBytes();

// Reconstructs a single physical Z slice from a ctstudio-recon-session/v1 archive using the exact
// same pose, Z-convention, intensity-domain, and direct-mapping semantics as official v1 export.
SessionV1PreviewResult reconstructSessionV1PreviewSlice(
    const QString &sessionRootDir,
    const ReconGeometry &requestedGeom,
    const ReconRoiBox &roi,
    double zMm,
    HardwareProfile hardwareProfile,
    const SessionV1ExpectedIdentity &expectedIdentity = {},
    const QString &cacheIdentityToken = {},
    const std::atomic<bool> *cancelFlag = nullptr,
    const ProgressCallback &progressCb = nullptr);

} // namespace ct::recon
