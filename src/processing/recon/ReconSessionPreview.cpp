#include "processing/recon/ReconSessionPreview.h"

#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalScheduler.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconCoordTransform.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconProjectionSource.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <list>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint64_t kMaxSessionPreviewCacheBytes = 2ULL * 1024ULL * 1024ULL * 1024ULL;

struct SessionPreviewFrameKey {
    QString sessionKey;
    int frameIndex1Based = 0;

    bool operator==(const SessionPreviewFrameKey &o) const noexcept {
        return frameIndex1Based == o.frameIndex1Based && sessionKey == o.sessionKey;
    }
};

struct SessionPreviewFrameKeyHash {
    std::size_t operator()(const SessionPreviewFrameKey &k) const noexcept {
        return qHash(k.sessionKey) ^ (static_cast<std::size_t>(k.frameIndex1Based) * 2654435761ULL);
    }
};

struct CachedSessionPreviewFrame {
    CommittedProjectionRecord record;
    std::shared_ptr<const std::vector<float>> attPixels;
    std::uint64_t bytes = 0;
};

struct SessionV1PreviewCacheState {
    std::mutex mu;
    QString activeSessionKey;
    std::uint64_t totalBytes = 0;
    std::list<SessionPreviewFrameKey> lruOrder;
    struct Entry {
        CachedSessionPreviewFrame frame;
        std::list<SessionPreviewFrameKey>::iterator lruIt;
    };
    std::unordered_map<SessionPreviewFrameKey, Entry, SessionPreviewFrameKeyHash> map;
    // Cached Stage-2 Helical full-scan stripe delta keyed by "sessionKey|rad|strengthBits"
    QString stripeDeltaKey;
    std::shared_ptr<const std::vector<float>> stripeDelta;

    bool tryGet(const SessionPreviewFrameKey &key, CachedSessionPreviewFrame *out) {
        std::lock_guard<std::mutex> lk(mu);
        auto it = map.find(key);
        if (it == map.end()) return false;
        lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lruIt);
        if (out) *out = it->second.frame;
        return true;
    }

    std::shared_ptr<const std::vector<float>> tryGetStripeDelta(const QString &key) {
        std::lock_guard<std::mutex> lk(mu);
        return (stripeDeltaKey == key) ? stripeDelta : nullptr;
    }

    void putStripeDelta(const QString &key, const std::shared_ptr<const std::vector<float>> &delta) {
        std::lock_guard<std::mutex> lk(mu);
        stripeDeltaKey = key;
        stripeDelta = delta;
    }

    void insert(const SessionPreviewFrameKey &key, CachedSessionPreviewFrame frame) {
        if (!frame.attPixels || frame.attPixels->empty() || frame.bytes > kMaxSessionPreviewCacheBytes) return;
        std::lock_guard<std::mutex> lk(mu);
        if (activeSessionKey != key.sessionKey) {
            map.clear();
            lruOrder.clear();
            totalBytes = 0;
            activeSessionKey = key.sessionKey;
            stripeDeltaKey.clear();
            stripeDelta.reset();
        }
        while (totalBytes + frame.bytes > kMaxSessionPreviewCacheBytes && !lruOrder.empty()) {
            const SessionPreviewFrameKey victim = lruOrder.back();
            lruOrder.pop_back();
            auto vit = map.find(victim);
            if (vit != map.end()) {
                totalBytes -= vit->second.frame.bytes;
                map.erase(vit);
            }
        }
        auto it = map.find(key);
        if (it != map.end()) {
            totalBytes -= it->second.frame.bytes;
            it->second.frame = std::move(frame);
            totalBytes += it->second.frame.bytes;
            lruOrder.splice(lruOrder.begin(), lruOrder, it->second.lruIt);
        } else {
            lruOrder.push_front(key);
            const std::uint64_t added = frame.bytes;
            map.emplace(key, Entry{std::move(frame), lruOrder.begin()});
            totalBytes += added;
        }
    }

    void clear() {
        std::lock_guard<std::mutex> lk(mu);
        map.clear();
        lruOrder.clear();
        totalBytes = 0;
        activeSessionKey.clear();
        stripeDeltaKey.clear();
        stripeDelta.reset();
    }
};

SessionV1PreviewCacheState &sessionPreviewCache() {
    static SessionV1PreviewCacheState s;
    return s;
}

bool normalizeSessionAttenuation(const ReconSessionHeader &header,
                                 const std::vector<float> &darkField,
                                 const std::vector<float> &flatField,
                                 const std::vector<float> &raw,
                                 const AppliedCorrectionsFlags &recFlags,
                                 std::vector<float> *outAtt,
                                 QString *error) {
    if (!outAtt) return false;
    const std::size_t n = raw.size();
    outAtt->resize(n);
    if (header.intensityDomain == IntensityDomain::LineIntegral) {
        std::memcpy(outAtt->data(), raw.data(), n * sizeof(float));
        return true;
    }
    if (header.intensityDomain == IntensityDomain::NormalizedTransmission) {
        for (std::size_t i = 0; i < n; ++i) {
            (*outAtt)[i] = -std::log(std::max(raw[i], 1e-6f));
        }
        return true;
    }
    if (header.intensityDomain == IntensityDomain::CorrectedCounts ||
        (header.appliedCorrections.gainApplied || recFlags.gainApplied)) {
        const double scaleD = (header.calibrationScale.effectiveAirI0 > 0.0)
                                  ? header.calibrationScale.effectiveAirI0
                                  : header.darkFlat.fixedAirI0;
        if (scaleD <= 0.0 || !std::isfinite(scaleD)) {
            if (error) *error = QStringLiteral("Session v1 preview missing valid effectiveAirI0");
            return false;
        }
        const float invScale = static_cast<float>(1.0 / scaleD);
        const float zeroOff = static_cast<float>(header.calibrationScale.zeroOffset);
        for (std::size_t i = 0; i < n; ++i) {
            const float ratio = (raw[i] - zeroOff) * invScale;
            (*outAtt)[i] = -std::log(std::max(ratio, 1e-6f));
        }
        return true;
    }
    const bool applyDark = !header.appliedCorrections.offsetApplied && !recFlags.offsetApplied &&
                           darkField.size() == n;
    const bool applyFlat = !header.appliedCorrections.gainApplied && !recFlags.gainApplied &&
                           flatField.size() == n;
    const double fallbackScale = (header.calibrationScale.effectiveAirI0 > 0.0)
                                     ? header.calibrationScale.effectiveAirI0
                                     : header.darkFlat.fixedAirI0;
    if (!applyFlat && (fallbackScale <= 0.0 || !std::isfinite(fallbackScale))) {
        if (error) *error = QStringLiteral("Session v1 preview missing flat field or effectiveAirI0");
        return false;
    }
    for (std::size_t i = 0; i < n; ++i) {
        const float d = applyDark ? darkField[i] : 0.0f;
        const float num = raw[i] - d;
        const float den = applyFlat ? std::max(1.0f, flatField[i] - d)
                                    : std::max(1.0f, static_cast<float>(fallbackScale) - d);
        (*outAtt)[i] = -std::log(std::max(num / den, 1e-6f));
    }
    return true;
}

void computeSliceStats(ReconSliceResult *res) {
    if (!res || res->pixels.empty()) return;
    std::vector<float> finite;
    finite.reserve(res->pixels.size());
    float mn = 1e30f;
    float mx = -1e30f;
    for (float v : res->pixels) {
        if (!std::isfinite(v)) continue;
        finite.push_back(v);
        if (v < mn) mn = v;
        if (v > mx) mx = v;
    }
    if (finite.empty()) return;
    res->minVal = mn;
    res->maxVal = mx;
    const std::size_t i01 = static_cast<std::size_t>(0.01 * static_cast<double>(finite.size() - 1));
    const std::size_t i995 = static_cast<std::size_t>(0.995 * static_cast<double>(finite.size() - 1));
    std::nth_element(finite.begin(), finite.begin() + static_cast<std::ptrdiff_t>(i01), finite.end());
    res->p01Val = finite[i01];
    std::nth_element(finite.begin(), finite.begin() + static_cast<std::ptrdiff_t>(i995), finite.end());
    res->p995Val = finite[i995];
}

bool checkV1HeaderIdentity(const ReconSessionHeader &hdr,
                           const SessionV1ExpectedIdentity &expected,
                           QString *outError) {
    if (!expected.hasExpectation()) return true;
    const bool runMismatch = !expected.runId.trimmed().isEmpty() && hdr.runId != expected.runId;
    const bool shaMismatch = !expected.scanSessionSha256.trimmed().isEmpty() &&
                             hdr.rawSessionSha256.compare(expected.scanSessionSha256, Qt::CaseInsensitive) != 0;
    if (!runMismatch && !shaMismatch) return true;
    if (outError) {
        *outError = QStringLiteral(
            "Loaded v1 archive identity changed on disk (expected runId='%1', actual='%2', header SHA-256 mismatch=%3); "
            "refusing stale preview — please reload the directory first")
                        .arg(expected.runId, hdr.runId, shaMismatch ? QStringLiteral("true") : QStringLiteral("false"));
    }
    return false;
}

void applyHelicalPreviewPostAttenuation(const helical::HelicalGeometryParams &hp,
                                        const std::vector<float> &baseAtt,
                                        const std::vector<float> *stripeDelta,
                                        std::vector<float> *outAtt) {
    *outAtt = baseAtt;
    const std::size_t n = outAtt->size();
    if (stripeDelta && stripeDelta->size() == n) {
        for (std::size_t i = 0; i < n; ++i) {
            (*outAtt)[i] -= (*stripeDelta)[i];
        }
    }
    if (hp.bhcEnabled) {
        const double c0 = hp.bhcPolyCoeffs[0];
        const double c1 = hp.bhcPolyCoeffs[1];
        const double c2 = hp.bhcPolyCoeffs[2];
        for (std::size_t i = 0; i < n; ++i) {
            const double p = static_cast<double>((*outAtt)[i]);
            (*outAtt)[i] = static_cast<float>(c0 * p + c1 * p * p + c2 * p * p * p);
        }
    }
    if (hp.rotationDir == RotationDirection::CounterClockwise) {
        const int rows = hp.detRows;
        const int cols = hp.detCols;
        for (int r = 0; r < rows; ++r) {
            float *rowPtr = outAtt->data() + static_cast<std::size_t>(r) * cols;
            std::reverse(rowPtr, rowPtr + cols);
        }
    }
}

} // namespace

void clearSessionV1PreviewCache() {
    sessionPreviewCache().clear();
}

std::uint64_t sessionV1PreviewCacheBytes() {
    auto &c = sessionPreviewCache();
    std::lock_guard<std::mutex> lk(c.mu);
    return c.totalBytes;
}

SessionV1PreviewResult reconstructSessionV1PreviewSlice(
    const QString &sessionRootDir,
    const ReconGeometry &requestedGeom,
    const ReconRoiBox &roi,
    double zMm,
    HardwareProfile hardwareProfile,
    const SessionV1ExpectedIdentity &expectedIdentity,
    const QString &cacheIdentityToken,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) {
    SessionV1PreviewResult out;
    const auto t0 = std::chrono::steady_clock::now();

    const PrincipalPointResolutionMode ppMode =
        (requestedGeom.centerPolicy == ReconCenterPolicy::AcquisitionGeometryDirect)
            ? PrincipalPointResolutionMode::AllowRawSizeMidpointFallback
            : PrincipalPointResolutionMode::RequireExplicit;

    auto src = std::make_shared<CommittedStreamProjectionSource>(ppMode);
    QString err;
    if (!src->open(sessionRootDir, &err)) {
        if (expectedIdentity.hasExpectation()) out.archiveIdentityMismatch = true;
        out.slice.errorText = err.isEmpty() ? QStringLiteral("Failed to open v1 scan session") : err;
        return out;
    }

    const ReconSessionHeader hdr = src->header();
    if (!checkV1HeaderIdentity(hdr, expectedIdentity, &err)) {
        out.archiveIdentityMismatch = true;
        out.slice.errorText = err;
        return out;
    }

    ProjectionSourceWatermark wm;
    if (!src->refresh(&wm, &err)) {
        out.slice.errorText = err.isEmpty() ? QStringLiteral("Failed to refresh v1 projection stream") : err;
        return out;
    }
    if (wm.committedContiguousCount < 2) {
        out.slice.errorText = QStringLiteral("Insufficient committed projections for v1 preview (%1)")
                                  .arg(wm.committedContiguousCount);
        return out;
    }

    QString scaleDiag;
    if (!hdr.hasValidIntensityScale(&scaleDiag)) {
        out.slice.errorText = scaleDiag;
        return out;
    }

    QString artErr;
    if (!validateArtifactPipelineOptionsForModality(hdr.modality, requestedGeom.artifacts, &artErr)) {
        out.slice.errorText = artErr;
        return out;
    }

    if (hdr.modality == ReconModality::ConeBeam) {
        // Reuse LeapIncrementalReconSession on a 1-slice ROI centered at zMm so CBCT/TX v1 previews
        // share exact intensity domain, measured poses, TX offset, and direct-mapping semantics.
        ReconGeometry baseG = hdr.toBaseReconGeometry();
        const double voxX = (std::isfinite(requestedGeom.voxelWidthMm) && requestedGeom.voxelWidthMm > 1e-6)
                                ? requestedGeom.voxelWidthMm
                                : baseG.voxelWidthMm;
        const double voxZ = (std::isfinite(requestedGeom.voxelHeightMm) && requestedGeom.voxelHeightMm > 1e-6)
                                ? requestedGeom.voxelHeightMm
                                : voxX;
        ReconRoiBox singleRoi = roi;
        singleRoi.zMinMm = zMm - 0.5 * voxZ;
        singleRoi.zMaxMm = zMm + 0.5 * voxZ;

        IncrementalSessionOptions sOpts;
        sOpts.artifacts = requestedGeom.artifacts;
        sOpts.filterKernel = requestedGeom.filterKernel;
        sOpts.projectorModel = requestedGeom.projectorModel;
        sOpts.shortScanMode = requestedGeom.shortScanMode;
        sOpts.voxelWidthOverrideMm = voxX;
        sOpts.voxelHeightOverrideMm = voxZ;
        sOpts.hardwareProfile = hardwareProfile;
        sOpts.centerPolicy = requestedGeom.centerPolicy;
        sOpts.allowUnverifiedPreview = true;
        sOpts.enableProvisionalPreviewBeforeCor = true;
        sOpts.executeDeferredStage2InFinalize = false;
        if (requestedGeom.centerPolicy == ReconCenterPolicy::ManualFixed) {
            if (std::isfinite(requestedGeom.uCorPx) && requestedGeom.uCorPx >= 0.0) {
                sOpts.hasManualUCorOverride = true;
                sOpts.manualUCorOverridePx = requestedGeom.uCorPx;
            }
            if (std::isfinite(requestedGeom.vCenterPx)) {
                sOpts.hasManualVCenterOverride = true;
                sOpts.manualVCenterOverridePx = requestedGeom.vCenterPx;
            }
        }

        LeapIncrementalReconSession session;
        if (!session.open(src, singleRoi, sOpts, &err)) {
            out.slice.errorText = err.isEmpty() ? QStringLiteral("Failed to open v1 CBCT preview session") : err;
            return out;
        }
        const IncrementalStepResult st = session.stepIncremental(cancelFlag);
        if (cancelFlag && cancelFlag->load()) {
            out.slice.errorText = QStringLiteral("Canceled");
            return out;
        }
        if (!st.ok) {
            out.slice.errorText = st.errorText.isEmpty() ? QStringLiteral("Session v1 CBCT preview failed") : st.errorText;
            return out;
        }
        const IncrementalPreviewSlice ps = session.getPreviewSlice(zMm);
        if (!ps.ok) {
            out.slice.errorText = ps.errorText.isEmpty() ? QStringLiteral("Session v1 CBCT preview unavailable") : ps.errorText;
            return out;
        }
        out.slice.ok = true;
        out.slice.width = ps.width;
        out.slice.height = ps.height;
        out.slice.zMm = zMm;
        out.slice.uCorPx = ps.activeUCorPx;
        out.slice.pixels = ps.pixels;
        out.deferredArtifacts = session.pendingWork().deferredArtifacts;
        out.slice.backendUsed = QStringLiteral("SessionV1-LEAP");
        out.slice.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        computeSliceStats(&out.slice);
        return out;
    }

    if (hdr.modality != ReconModality::Helical) {
        out.slice.errorText = QStringLiteral("Session v1 preview supports HelicalCBCT and ConeBeam/TX modalities");
        return out;
    }

    // HelicalCBCT Session V1 preview: exact mirror of HelicalIncrementalReconSession::reconstructSlab
    // (measured SZ + cumulativeAngleDeg, FirstFrame/Midpoint Z convention, Upward/Downward direction,
    // LineIntegral/NormalizedTransmission/CorrectedCounts/RawCounts domain, direct principal point,
    // and isolated per-archive/per-generation preview cache).
    std::vector<float> darkField, flatField;
    if (!src->loadFrozenDarkField(&darkField, &err) || !src->loadFrozenFlatField(&flatField, &err)) {
        out.slice.errorText = err;
        return out;
    }

    ReconGeometry g = hdr.toBaseReconGeometry();
    if (std::isfinite(requestedGeom.voxelWidthMm) && requestedGeom.voxelWidthMm > 1e-6) {
        g.voxelWidthMm = requestedGeom.voxelWidthMm;
        g.voxelHeightMm = (std::isfinite(requestedGeom.voxelHeightMm) && requestedGeom.voxelHeightMm > 1e-6)
                              ? requestedGeom.voxelHeightMm
                              : requestedGeom.voxelWidthMm;
    } else if (std::isfinite(requestedGeom.voxelHeightMm) && requestedGeom.voxelHeightMm > 1e-6) {
        g.voxelHeightMm = requestedGeom.voxelHeightMm;
    }

    helical::HelicalGeometryParams hp = g.toHelicalParams();
    hp.totalFrames = hdr.plannedProjectionCount;
    hp.projsPerTurn = std::max(1, hdr.projsPerTurn);
    hp.pitchMmPerTurn = hdr.helical.plannedPitchMmPerTurn;
    hp.turns = hdr.helical.plannedTurns;
    hp.helicalDir = hdr.helical.helicalDir;
    hp.verticalFlip = false;
    hp.uCorPx = hdr.detector.effectiveCenterColPx();
    hp.vCenterPx = hdr.detector.principalPointOutputY;
    if (requestedGeom.centerPolicy == ReconCenterPolicy::ManualFixed) {
        if (std::isfinite(requestedGeom.uCorPx) && requestedGeom.uCorPx >= 0.0) hp.uCorPx = requestedGeom.uCorPx;
        if (std::isfinite(requestedGeom.vCenterPx)) hp.vCenterPx = requestedGeom.vCenterPx;
    } else if (requestedGeom.centerPolicy == ReconCenterPolicy::AutoCalibrate) {
        if (std::isfinite(requestedGeom.uCorPx) && requestedGeom.uCorPx >= 0.0) hp.uCorPx = requestedGeom.uCorPx;
    }

    ReconGeometry bhcGeom = requestedGeom;
    resolveEffectiveBhcPolyCoeffs(bhcGeom.artifacts.bhc, bhcGeom.artifacts.bhc.polyCoeffs);
    hp.bhcEnabled = bhcGeom.artifacts.bhc.enabled &&
                    (bhcGeom.artifacts.bhc.method == BeamHardeningMethod::SingleMaterialPoly ||
                     bhcGeom.artifacts.bhc.method == BeamHardeningMethod::LeapBHC);
    for (int i = 0; i < 3; ++i) hp.bhcPolyCoeffs[i] = bhcGeom.artifacts.bhc.polyCoeffs[i];

    const int nx = roi.nx(hp.voxelSizeMm);
    const int ny = roi.ny(hp.voxelSizeMm);
    if (nx <= 0 || ny <= 0) {
        out.slice.errorText = QStringLiteral("Invalid ROI dimensions for Session v1 Helical preview");
        return out;
    }

    const double zMin = zMm - 0.5 * hp.voxelSizeMm;
    const double zMax = zMm + 0.5 * hp.voxelSizeMm;
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double fovRadius = std::max(1.0, std::hypot(maxAbsX, maxAbsY));
    const double halfFan = std::asin(std::clamp(fovRadius / std::max(1.0, hp.sodMm), 0.01, 0.92));
    const int piMargin = static_cast<int>(
        std::ceil((0.5 * kPi + halfFan) / (2.0 * kPi) * static_cast<double>(std::max(1, hp.projsPerTurn)))) + 16;

    const int nPlanned = std::max(2, hdr.plannedProjectionCount);
    const int nAvail = std::min(nPlanned, wm.committedContiguousCount);
    const double dz = std::max(1e-9, hp.dzPerFrameMm());
    const double dirSign = (hp.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double kRef0 = (hdr.helical.zReferenceConvention == ZReferenceConvention::FirstFrame)
                             ? 0.0
                             : (0.5 * static_cast<double>(nPlanned));
    const double kA = dirSign * zMin / dz + kRef0;
    const double kB = dirSign * zMax / dz + kRef0;
    const int lo0 = std::clamp(static_cast<int>(std::floor(std::min(kA, kB))) - piMargin, 0, nAvail - 2);
    const int hi0 = std::clamp(static_cast<int>(std::ceil(std::max(kA, kB))) + piMargin, lo0, nAvail - 2);
    const int reqLo1 = lo0 + 1;
    const int reqHi1 = hi0 + 1;
    const int nViews = reqHi1 - reqLo1 + 1;

    const helical::HardwareCaps caps = helical::probeHardwareCaps();
    const helical::HelicalRoiBox schedRoi{roi.xMinMm, roi.xMaxMm, roi.yMinMm, roi.yMaxMm, roi.zMinMm, roi.zMaxMm};
    const helical::HardwareSchedule sched = helical::computeHardwareSchedule(caps, hp, schedRoi, hardwareProfile);
    const int cpuThreads = std::max(1, sched.cpuWorkerThreads);

    const auto gridMap = makeHelicalBackprojectGridMapping(hp.rotationDir, roi, ny, hp.voxelSizeMm);
    const helical::HelicalRoiBox bpRoi{roi.xMinMm, roi.xMaxMm, gridMap.bpYMinMm, gridMap.bpYMaxMm, roi.zMinMm, roi.zMaxMm};
    const helical::KatsevichTables tables = helical::buildKatsevichTables(hp, bpRoi);

    const QString sessionKey = QStringLiteral("v1|%1|%2|%3")
                                   .arg(hdr.runId, hdr.rawSessionSha256.trimmed().toLower(), cacheIdentityToken);

    std::vector<float> rawBuf;
    auto fetchBaseAtt = [&](int idx1, CommittedProjectionRecord *outRec,
                            std::shared_ptr<const std::vector<float>> *outBase,
                            QString *outErr) -> bool {
        ++out.totalProjectionReads;
        const SessionPreviewFrameKey key{sessionKey, idx1};
        CachedSessionPreviewFrame cached;
        if (sessionPreviewCache().tryGet(key, &cached) && cached.attPixels) {
            ++out.previewCacheHits;
            if (outRec) *outRec = cached.record;
            if (outBase) *outBase = std::move(cached.attPixels);
            return true;
        }
        CommittedProjectionRecord rec;
        if (!src->readProjectionRecord(idx1, &rec, outErr) ||
            !src->loadProjectionPixels(idx1, &rawBuf, outErr)) {
            return false;
        }
        auto baseAtt = std::make_shared<std::vector<float>>();
        if (!normalizeSessionAttenuation(hdr, darkField, flatField, rawBuf, rec.appliedCorrections, baseAtt.get(), outErr)) {
            return false;
        }
        CachedSessionPreviewFrame entry;
        entry.record = rec;
        entry.attPixels = baseAtt;
        entry.bytes = static_cast<std::uint64_t>(baseAtt->size()) * sizeof(float);
        sessionPreviewCache().insert(key, std::move(entry));
        if (outRec) *outRec = rec;
        if (outBase) *outBase = std::move(baseAtt);
        return true;
    };

    // Match HelicalIncrementalReconSession Stage-2 Projection Stripe Median RAR when all planned frames
    // are committed; on partial/live scans explicitly report RAR as deferred instead of silently omitting it.
    std::shared_ptr<const std::vector<float>> stripeDelta;
    if (requestedGeom.artifacts.ring.enabled &&
        requestedGeom.artifacts.ring.method != RingRemovalMethod::None) {
        if (nAvail < nPlanned) {
            out.deferredArtifacts.push_back(
                QStringLiteral("Projection Stripe Median RAR (%1/%2 frames)").arg(nAvail).arg(nPlanned));
        } else {
            const int rad = std::clamp(requestedGeom.artifacts.ring.radiusPx, 1, 32);
            const double strD = std::clamp(requestedGeom.artifacts.ring.strength, 0.0, 1.0);
            std::uint64_t strBits = 0;
            std::memcpy(&strBits, &strD, sizeof(double));
            const QString deltaKey = QStringLiteral("%1|r=%2|s=%3").arg(sessionKey).arg(rad).arg(strBits);
            stripeDelta = sessionPreviewCache().tryGetStripeDelta(deltaKey);
            if (!stripeDelta) {
                const int rows = hp.detRows;
                const int cols = hp.detCols;
                const std::size_t frameN = static_cast<std::size_t>(rows) * cols;
                std::vector<double> meanImg(frameN, 0.0);
                for (int i = 0; i < nPlanned; ++i) {
                    if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
                        out.slice.errorText = QStringLiteral("Canceled");
                        return out;
                    }
                    std::shared_ptr<const std::vector<float>> baseAtt;
                    if (!fetchBaseAtt(i + 1, nullptr, &baseAtt, &out.slice.errorText) || !baseAtt ||
                        baseAtt->size() != frameN) {
                        if (out.slice.errorText.isEmpty()) {
                            out.slice.errorText = QStringLiteral("Failed to load projection %1 for Helical RAR preview").arg(i + 1);
                        }
                        return out;
                    }
                    for (std::size_t p = 0; p < frameN; ++p) meanImg[p] += static_cast<double>((*baseAtt)[p]);
                }
                const double invN = 1.0 / static_cast<double>(std::max(1, nPlanned));
                const float strength = static_cast<float>(strD);
                auto deltaBuf = std::make_shared<std::vector<float>>(frameN, 0.0f);
                std::vector<float> win;
                win.reserve(static_cast<std::size_t>(2 * rad + 1));
                for (int r = 0; r < rows; ++r) {
                    for (int c = 0; c < cols; ++c) {
                        win.clear();
                        const int c0 = std::max(0, c - rad);
                        const int c1 = std::min(cols - 1, c + rad);
                        for (int k = c0; k <= c1; ++k) {
                            win.push_back(static_cast<float>(meanImg[static_cast<std::size_t>(r) * cols + k] * invN));
                        }
                        const std::size_t mid = win.size() / 2;
                        std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(mid), win.end());
                        const float curMean = static_cast<float>(meanImg[static_cast<std::size_t>(r) * cols + c] * invN);
                        (*deltaBuf)[static_cast<std::size_t>(r) * cols + c] = strength * (curMean - win[mid]);
                    }
                }
                sessionPreviewCache().putStripeDelta(deltaKey, deltaBuf);
                stripeDelta = std::move(deltaBuf);
            }
        }
    }

    auto fetchView = [&](int idx1, CommittedProjectionRecord *outRec, std::vector<float> *outAtt, QString *outErr) -> bool {
        std::shared_ptr<const std::vector<float>> baseAtt;
        if (!fetchBaseAtt(idx1, outRec, &baseAtt, outErr) || !baseAtt) return false;
        applyHelicalPreviewPostAttenuation(hp, *baseAtt, stripeDelta.get(), outAtt);
        return true;
    };

    out.slice.width = nx;
    out.slice.height = ny;
    out.slice.zMm = zMm;
    out.slice.uCorPx = hp.uCorPx;
    out.slice.pixels.assign(static_cast<std::size_t>(nx) * ny, 0.0f);

    CommittedProjectionRecord recCur, recNext;
    std::vector<float> attCur, attNext, filtered;
    if (!fetchView(reqLo1, &recCur, &attCur, &out.slice.errorText)) return out;

    for (int j = 0; j < nViews; ++j) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            out.slice.errorText = QStringLiteral("Canceled");
            return out;
        }
        const int idx1 = reqLo1 + j;
        const int nextIdx1 = std::min(nAvail, idx1 + 1);
        if (!fetchView(nextIdx1, &recNext, &attNext, &out.slice.errorText)) return out;

        helical::filterPairKatsevichCpu(attCur.data(), attNext.data(), hp, tables, cpuThreads, &filtered);
        const double angRad = gridMap.mapAngleRad(recCur.cumulativeAngleDeg);
        const double zSrc = hdr.helical.sourceZFromSzMm(recCur.szMm, hdr.plannedProjectionCount, hp.projsPerTurn);
        helical::backprojectViewCpu(
            filtered.data(), hp, angRad, zSrc, roi.xMinMm, gridMap.bpYMinMm, zMin,
            hp.voxelSizeMm, nx, ny, 1, tables.uCorPx, cpuThreads, out.slice.pixels.data());

        attCur.swap(attNext);
        recCur = recNext;

        if (progressCb && ((j + 1) % 20 == 0 || j + 1 == nViews)) {
            ReconProgress pr;
            pr.currentView = j + 1;
            pr.slabViews = nViews;
            pr.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            pr.stageText = QStringLiteral("SessionV1 Helical preview (%1/%2)").arg(j + 1).arg(nViews);
            progressCb(pr);
        }
    }

    if (gridMap.ccw) flipVolumeRowsY(out.slice.pixels.data(), nx, ny, 1);

    const int hitPct = static_cast<int>(
        100.0 * static_cast<double>(out.previewCacheHits) /
        static_cast<double>(std::max<std::size_t>(1, out.totalProjectionReads)));
    out.slice.ok = true;
    out.slice.backendUsed = QStringLiteral("SessionV1-Helical (RAM %1%)").arg(hitPct);
    out.slice.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    computeSliceStats(&out.slice);
    return out;
}

} // namespace ct::recon
