#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapReconInternal.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconScheduler.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::recon {
namespace {

QString makeRoiSignature(const ReconRoiBox &roi, const ReconGeometry &g) {
    return QStringLiteral("%1,%2,%3,%4,%5,%6|%7,%8")
        .arg(roi.xMinMm, 0, 'f', 4)
        .arg(roi.xMaxMm, 0, 'f', 4)
        .arg(roi.yMinMm, 0, 'f', 4)
        .arg(roi.yMaxMm, 0, 'f', 4)
        .arg(roi.zMinMm, 0, 'f', 4)
        .arg(roi.zMaxMm, 0, 'f', 4)
        .arg(g.voxelWidthMm, 0, 'f', 6)
        .arg(g.voxelHeightMm, 0, 'f', 6);
}

} // namespace

bool LeapIncrementalReconSession::open(std::shared_ptr<IProjectionSource> source,
                                       const ReconRoiBox &roi,
                                       const IncrementalSessionOptions &options,
                                       QString *error) {
    source_ = std::move(source);
    roi_ = roi;
    options_ = options;
    state_ = SessionRunState::Idle;
    progress_ = {};
    pendingWork_ = {};
    slabs_.clear();
    darkField_.clear();
    flatField_.clear();

    if (!source_) {
        if (error) *error = QStringLiteral("Null projection source");
        state_ = SessionRunState::Failed;
        return false;
    }
    header_ = source_->header();
    if (!header_.valid) {
        if (error) *error = QStringLiteral("Projection source has invalid session header");
        state_ = SessionRunState::Failed;
        return false;
    }
    if (header_.modality != ReconModality::ConeBeam) {
        if (error) *error = QStringLiteral("LeapIncrementalReconSession requires ConeBeam / TxOffsetCBCT modality");
        state_ = SessionRunState::Failed;
        return false;
    }

    geom_ = header_.toBaseReconGeometry();
    geom_.filterKernel = options_.filterKernel;

    nx_ = roi_.nx(geom_.voxelWidthMm);
    ny_ = roi_.ny(geom_.voxelWidthMm);
    totalNz_ = roi_.nz(geom_.voxelHeightMm);
    if (nx_ <= 0 || ny_ <= 0 || totalNz_ <= 0) {
        if (error) *error = QStringLiteral("Invalid ROI dimensions for incremental CBCT session");
        state_ = SessionRunState::Failed;
        return false;
    }

    if (!source_->loadFrozenDarkField(&darkField_, error)) {
        state_ = SessionRunState::Failed;
        return false;
    }
    if (!source_->loadFrozenFlatField(&flatField_, error)) {
        state_ = SessionRunState::Failed;
        return false;
    }

    const int nPlanned = header_.plannedProjectionCount;
    const double spanAbs = std::abs(header_.plannedAngularSpanDeg);
    closed360Seam_ = (nPlanned >= 3 && std::abs(spanAbs - 360.0) <= 0.5 &&
                      header_.projsPerTurn > 0 && nPlanned == header_.projsPerTurn + 1);
    plannedStepDeg_ = (closed360Seam_ && nPlanned > 1)
                          ? (spanAbs / static_cast<double>(nPlanned - 1))
                          : (spanAbs / static_cast<double>(std::max(1, nPlanned)));

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    const HardwareSchedule sched =
        computeUnifiedHardwareSchedule(caps, geom_, roi_, options_.hardwareProfile, {}, options_.exportOpts.bitDepth);
    useGpu_ = sched.useGpu && !sched.activeGpuIds.empty();
    gpuId_ = useGpu_ ? sched.activeGpuIds.front() : -1;

    // Partition volume into Z-slabs and enforce resident memory budget
    const std::uint64_t availRamBytes =
        std::max<std::uint64_t>(512ULL * 1024ULL * 1024ULL,
                                caps.freeRamBytes > 0 ? caps.freeRamBytes : caps.totalRamBytes);
    const std::uint64_t residentBudgetBytes =
        (options_.maxResidentVolumeBytesOverride > 0)
            ? options_.maxResidentVolumeBytesOverride
            : std::max<std::uint64_t>(256ULL * 1024ULL * 1024ULL, availRamBytes / 3ULL);
    const std::uint64_t sliceBytes = static_cast<std::uint64_t>(nx_) * static_cast<std::uint64_t>(ny_) * sizeof(float);
    int slabStep = std::clamp(sched.slabNz, 1, std::max(1, totalNz_));
    if (options_.maxResidentVolumeBytesOverride > 0 && sliceBytes > 0) {
        const int budgetSlices = std::max(1, static_cast<int>(residentBudgetBytes / sliceBytes));
        slabStep = std::min(slabStep, budgetSlices);
    }
    std::uint64_t usedResidentBytes = 0;
    int slabIdx = 0;
    for (int z0 = 0; z0 < totalNz_; z0 += slabStep, ++slabIdx) {
        SlabPlan sp;
        sp.slabIndex = slabIdx;
        sp.zStart = z0;
        sp.zCount = std::min(slabStep, totalNz_ - z0);
        const std::uint64_t slabBytes = sliceBytes * static_cast<std::uint64_t>(sp.zCount);
        if (slabIdx == 0 || (usedResidentBytes + slabBytes <= residentBudgetBytes)) {
            sp.resident = true;
            sp.accumVolume.assign(static_cast<std::size_t>(sp.zCount) * ny_ * nx_, 0.0f);
            usedResidentBytes += slabBytes;
        } else {
            sp.resident = false;
        }
        slabs_.push_back(std::move(sp));
    }

    progress_.totalSlabs = static_cast<int>(slabs_.size());
    if (header_.detector.corInitMode == CorInitMode::PendingAuto) {
        double seedResPx = 0.0;
        VerifiedHistoricalCorRecord matchedRec;
        QString seedReason;
        if (matchVerifiedHistoricalCor(header_, options_.historicalCorRecords, &seedResPx, &matchedRec, &seedReason)) {
            progress_.corRecord.centerSource = CorCenterSource::HistoricalVerifiedSeed;
            progress_.corRecord.provisionalCorResidualPx = seedResPx;
            progress_.corRecord.matchedHistoryRunId = matchedRec.sourceRunId;
            progress_.corRecord.note = seedReason;
        } else {
            progress_.corRecord.centerSource = CorCenterSource::NominalGeometrySeed;
            progress_.corRecord.provisionalCorResidualPx = 0.0;
            progress_.corRecord.note = seedReason;
        }
        // Recompute cropped detector coordinates from current principalPointOutputX + physical residual
        // (NEVER reuse old ROI local pixel center; preserve actual TX tau!).
        geom_.uCorPx = header_.detector.principalPointOutputX + progress_.corRecord.provisionalCorResidualPx;
        progress_.corRecord.status = CorSolveStatus::WaitingForCoverage;
    } else {
        progress_.corRecord.status = CorSolveStatus::NotRequired;
        progress_.corRecord.centerSource = CorCenterSource::LockedManual;
        progress_.corRecord.solvedCorResidualPx = header_.detector.corResidualPx;
    }
    evaluatePendingWork();

    if (!checkOrPersistRestartState(error)) {
        return false;
    }

    QString scaleDiag;
    if (!header_.hasValidIntensityScale(&scaleDiag)) {
        pendingWork_.missingCalibrationScale = true;
        pendingWork_.reasons.push_back(scaleDiag);
        state_ = SessionRunState::WaitingForCalibrationScale;
        writeStateFile(scaleDiag);
        return true;
    }

    state_ = (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage)
                 ? SessionRunState::WaitingForCor
                 : SessionRunState::Active;
    writeStateFile(QStringLiteral("Session opened"));
    return true;
}

bool LeapIncrementalReconSession::checkOrPersistRestartState(QString *error) {
    if (options_.exportOpts.outputDir.trimmed().isEmpty()) return true;
    const QString statePath = QDir(options_.exportOpts.outputDir).filePath(QStringLiteral("recon_session_state.json"));
    if (QFileInfo::exists(statePath)) {
        QFile f(statePath);
        if (f.open(QIODevice::ReadOnly)) {
            const QJsonObject prev = QJsonDocument::fromJson(f.readAll()).object();
            const QString prevRunId = prev.value(QStringLiteral("runId")).toString();
            const QString prevGeomVer = prev.value(QStringLiteral("geomCalibVersion")).toString();
            const QString prevSessSha = prev.value(QStringLiteral("scanSessionSha256")).toString();
            if (prevRunId == header_.runId &&
                (prevGeomVer != header_.geomCalibVersion ||
                 prevSessSha.compare(header_.rawSessionSha256, Qt::CaseInsensitive) != 0)) {
                state_ = SessionRunState::Conflict;
                if (error) {
                    *error = QStringLiteral("Geometry/calibration version changed since previous session state (refusing to reuse)");
                }
                return false;
            }
            // Same runId + same calibration/session hash: safe restart replay from committed projections on disk
            // (in-memory accumulators are freshly zeroed so zero double-accumulation is guaranteed).
        }
    }
    return true;
}

bool LeapIncrementalReconSession::writeStateFile(const QString &note) const {
    if (options_.exportOpts.outputDir.trimmed().isEmpty()) return true;
    QDir().mkpath(options_.exportOpts.outputDir);
    const QString statePath = QDir(options_.exportOpts.outputDir).filePath(QStringLiteral("recon_session_state.json"));
    QJsonObject obj;
    obj.insert(QStringLiteral("schemaVersion"), 1);
    obj.insert(QStringLiteral("runId"), header_.runId);
    obj.insert(QStringLiteral("geomCalibVersion"), header_.geomCalibVersion);
    obj.insert(QStringLiteral("scanSessionSha256"), header_.rawSessionSha256);
    obj.insert(QStringLiteral("roiSignature"), makeRoiSignature(roi_, geom_));
    obj.insert(QStringLiteral("state"), sessionRunStateToString(state_));
    obj.insert(QStringLiteral("processedUpToIndex"), progress_.processedUpToIndex);
    obj.insert(QStringLiteral("reusableOfficialViewsCommitted"), progress_.reusableOfficialViewsCommitted);
    obj.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
    obj.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
    obj.insert(QStringLiteral("provisionalCorResidualPx"), progress_.corRecord.provisionalCorResidualPx);
    obj.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
    obj.insert(QStringLiteral("reusedProvisionalAccumulation"), progress_.corRecord.reusedProvisionalAccumulation);
    obj.insert(QStringLiteral("replayTriggered"), progress_.corRecord.replayTriggered);
    obj.insert(QStringLiteral("corConfidence"), progress_.corRecord.confidence);
    obj.insert(QStringLiteral("activeUCorPx"), geom_.uCorPx);
    obj.insert(QStringLiteral("note"), note);
    QSaveFile sf(statePath);
    if (!sf.open(QIODevice::WriteOnly)) return false;
    sf.write(QJsonDocument(obj).toJson(QJsonDocument::Indented));
    return sf.commit();
}

void LeapIncrementalReconSession::evaluatePendingWork() {
    pendingWork_ = {};
    for (const auto &sp : slabs_) {
        if (!sp.resident) {
            pendingWork_.pendingSlabIndices.push_back(sp.slabIndex);
        }
    }
    if (!pendingWork_.pendingSlabIndices.isEmpty()) {
        pendingWork_.reasons.push_back(
            QStringLiteral("Memory/VRAM cap: %1 slab(s) deferred for finalize backfill")
                .arg(pendingWork_.pendingSlabIndices.size()));
    }
    if (options_.artifacts.ring.enabled && options_.artifacts.ring.method != RingRemovalMethod::None) {
        pendingWork_.deferredArtifacts.push_back(QStringLiteral("RAR (full-scan projection statistics)"));
        pendingWork_.requiresFullRecompute = true;
    }
    if (options_.artifacts.bhc.enabled &&
        options_.artifacts.bhc.method == BeamHardeningMethod::DualMaterialIterative) {
        pendingWork_.deferredArtifacts.push_back(QStringLiteral("Dual-Material Iterative iBHC"));
        pendingWork_.requiresFullRecompute = true;
    }
    if (options_.artifacts.mar.enabled && options_.artifacts.mar.method != MetalArtifactMethod::None) {
        pendingWork_.deferredArtifacts.push_back(QStringLiteral("MAR (FS-MAR / NMAR)"));
        pendingWork_.requiresFullRecompute = true;
    }
    if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage) {
        pendingWork_.waitingForAutoCor = true;
        pendingWork_.reasons.push_back(QStringLiteral("Waiting for B-side auto-COR coverage before official accumulation"));
    }
    if (pendingWork_.requiresFullRecompute) {
        pendingWork_.reasons.push_back(QStringLiteral("Full-scan-only artifact pipeline requested; online accumulation serves preview"));
    }
}

IncrementalStepResult LeapIncrementalReconSession::stepIncremental(const std::atomic<bool> *cancelFlag) {
    IncrementalStepResult res;
    if (state_ == SessionRunState::WaitingForCalibrationScale) {
        source_->refresh(&res.watermark, nullptr);
        res.ok = true;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = QStringLiteral("Waiting for calibrationScale.effectiveAirI0 (> 0)");
        return res;
    }
    if (state_ == SessionRunState::Aborted || state_ == SessionRunState::Conflict || state_ == SessionRunState::Failed) {
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = QStringLiteral("Session is in terminal state: %1").arg(sessionRunStateToString(state_));
        return res;
    }

    QString refErr;
    if (!source_->refresh(&res.watermark, &refErr)) {
        state_ = res.watermark.hasConflict ? SessionRunState::Conflict : SessionRunState::Failed;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = refErr;
        writeStateFile(refErr);
        return res;
    }

    if (res.watermark.finalManifestPresent &&
        (res.watermark.finalManifestState == SessionRunState::Aborted ||
         res.watermark.finalManifestState == SessionRunState::Failed)) {
        state_ = res.watermark.finalManifestState;
        res.ok = true;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        writeStateFile(QStringLiteral("Scan aborted/failed by acquisition"));
        return res;
    }

    if (!options_.allowUnverifiedPreview &&
        (res.watermark.untrustedPoseCount > 0 || res.watermark.outOfTolerancePoseCount > 0)) {
        res.ok = false;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = QStringLiteral("Untrusted or out-of-tolerance poses rejected");
        return res;
    }

    // 1-view lookahead for exact non-uniform measured angular step weight:
    // While K < plannedCount, commit strictly up to K - 1; once K == plannedCount, flush through N.
    const int kContig = res.watermark.committedContiguousCount;
    const int nPlanned = header_.plannedProjectionCount;

    // B-side automatic COR: solve & lock once earliest coverage arrives;
    // also allow re-evaluation from FailedLowConfidence when additional valid views arrive!
    const bool needsCorAttempt =
        (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage) ||
        (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence &&
         kContig > progress_.corRecord.lastAttemptedContiguousView);
    if (needsCorAttempt) {
        QString corErr;
        if (!trySolveAutoCorIfReady(kContig, cancelFlag, &corErr)) {
            res.ok = false;
            res.state = state_;
            res.progress = progress_;
            res.pendingWork = pendingWork_;
            res.errorText = corErr;
            return res;
        }
        if (state_ == SessionRunState::MemoryInsufficient) {
            res.ok = true;
            res.state = state_;
            res.progress = progress_;
            res.pendingWork = pendingWork_;
            res.errorText = progress_.corRecord.note;
            return res;
        }
        if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
            progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
            state_ = SessionRunState::WaitingForCor;
        }
    }
    if (state_ == SessionRunState::MemoryInsufficient) {
        res.ok = true;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = progress_.corRecord.note;
        return res;
    }

    const bool corUnconfirmed =
        (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
         progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
    if (corUnconfirmed && !options_.enableProvisionalPreviewBeforeCor) {
        res.ok = true;
        res.state = state_;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        if (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
            res.errorText = progress_.corRecord.note;
        }
        return res;
    }

    const int readyUpTo = (kContig >= nPlanned) ? nPlanned : std::max(0, kContig - 1);
    const int firstNew = progress_.processedUpToIndex + 1;

    if (readyUpTo >= firstNew) {
        std::vector<int> residentSlabs;
        for (const auto &sp : slabs_) {
            if (sp.resident) residentSlabs.push_back(sp.slabIndex);
        }
        if (progress_.corRecord.replayInProgress) {
            progress_.corRecord.replayTotalViews = std::max(progress_.corRecord.replayTotalViews, readyUpTo);
        }
        QString bErr;
        const bool flushFinal = (readyUpTo == nPlanned);
        if (!accumulateViewBatchIntoSlabs(firstNew, readyUpTo, flushFinal, residentSlabs, cancelFlag, &bErr)) {
            res.ok = false;
            res.state = state_;
            res.progress = progress_;
            res.pendingWork = pendingWork_;
            res.errorText = bErr;
            return res;
        }
        const int delta = readyUpTo - firstNew + 1;
        progress_.processedUpToIndex = readyUpTo;
        if (!corUnconfirmed && !pendingWork_.requiresFullRecompute) {
            progress_.reusableOfficialViewsCommitted += delta;
        }
        if (progress_.corRecord.replayInProgress) {
            progress_.corRecord.replayCompletedViews = readyUpTo;
            progress_.corRecord.replayInProgress = false;
        }
        res.newlyProcessedViews = delta;
        writeStateFile(corUnconfirmed
                           ? QStringLiteral("Provisional preview accumulated views 1..%1 (%2)")
                                 .arg(readyUpTo)
                                 .arg(corCenterSourceToString(progress_.corRecord.centerSource))
                           : QStringLiteral("Accumulated views 1..%1").arg(readyUpTo));
    }

    res.ok = true;
    res.state = state_;
    res.progress = progress_;
    res.pendingWork = pendingWork_;
    if (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
        res.errorText = progress_.corRecord.note;
    }
    return res;
}

IncrementalPreviewSlice LeapIncrementalReconSession::getPreviewSlice(double zMm) const {
    IncrementalPreviewSlice out;
    out.zMm = zMm;
    out.width = nx_;
    out.height = ny_;
    out.accumulatedViews = progress_.processedUpToIndex;
    out.plannedViews = header_.plannedProjectionCount;
    out.corCenterSource = progress_.corRecord.centerSource;
    out.activeUCorPx = geom_.uCorPx;
    out.activeCorResidualPx = geom_.uCorPx - header_.detector.principalPointOutputX;
    out.recomputeInProgress = progress_.corRecord.replayInProgress;
    out.recomputeProgress01 =
        (progress_.corRecord.replayTotalViews > 0)
            ? std::clamp(static_cast<double>(progress_.corRecord.replayCompletedViews) /
                             static_cast<double>(progress_.corRecord.replayTotalViews),
                         0.0, 1.0)
            : (progress_.corRecord.replayTriggered ? 1.0 : 0.0);
    if (totalNz_ <= 0 || slabs_.empty()) {
        out.errorText = QStringLiteral("Session not initialized");
        return out;
    }
    const int iz = std::clamp(
        static_cast<int>(std::floor((zMm - roi_.zMinMm) / std::max(1e-9, geom_.voxelHeightMm))),
        0, totalNz_ - 1);
    for (const auto &sp : slabs_) {
        if (iz >= sp.zStart && iz < sp.zStart + sp.zCount) {
            if (sp.accumVolume.empty()) {
                out.errorText = QStringLiteral("Requested slice z=%1 mm belongs to non-resident slab #%2 (deferred to finalize)")
                                    .arg(zMm, 0, 'f', 2)
                                    .arg(sp.slabIndex);
                return out;
            }
            const int localZ = iz - sp.zStart;
            const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
            out.pixels.resize(sliceN);
            const float *src = sp.accumVolume.data() + static_cast<std::size_t>(localZ) * sliceN;
            const bool corPending =
                (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
                 progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
            out.isProvisional = corPending || pendingWork_.requiresFullRecompute ||
                                (progress_.processedUpToIndex < header_.plannedProjectionCount);
            const bool isFinal = (state_ == SessionRunState::Completed &&
                                  progress_.processedUpToIndex == header_.plannedProjectionCount &&
                                  !pendingWork_.requiresFullRecompute && !corPending);
            const float previewScale =
                (!isFinal && progress_.processedUpToIndex > 0)
                    ? (static_cast<float>(header_.plannedProjectionCount) /
                       static_cast<float>(progress_.processedUpToIndex))
                    : 1.0f;
            for (std::size_t i = 0; i < sliceN; ++i) out.pixels[i] = src[i] * previewScale;
            out.ok = true;
            out.isFinalOfficial = isFinal;
            out.statusNote = isFinal
                                 ? QStringLiteral("Official final slice (%1)")
                                       .arg(corCenterSourceToString(out.corCenterSource))
                                 : QStringLiteral("Provisional preview (%1/%2 views, source=%3, uCor=%4 px)")
                                       .arg(progress_.processedUpToIndex)
                                       .arg(header_.plannedProjectionCount)
                                       .arg(corCenterSourceToString(out.corCenterSource))
                                       .arg(out.activeUCorPx, 0, 'f', 2);
            return out;
        }
    }
    out.errorText = QStringLiteral("Slice z=%1 mm out of ROI").arg(zMm, 0, 'f', 2);
    return out;
}

IncrementalFinalizeResult LeapIncrementalReconSession::finalizeAndVerify(const std::atomic<bool> *cancelFlag) {
    IncrementalFinalizeResult out;
    out.outputDir = options_.exportOpts.outputDir;
    if (state_ == SessionRunState::WaitingForCalibrationScale || state_ == SessionRunState::MemoryInsufficient) {
        out.ok = true;
        out.publishable = false;
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = (state_ == SessionRunState::MemoryInsufficient)
                            ? QStringLiteral("Cannot publish: memory budget insufficient (%1)").arg(progress_.corRecord.note)
                            : QStringLiteral("Cannot publish: missing calibrationScale.effectiveAirI0 for CorrectedCounts");
        return out;
    }
    if (state_ == SessionRunState::Aborted || state_ == SessionRunState::Conflict) {
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = QStringLiteral("Cannot finalize session in state %1").arg(sessionRunStateToString(state_));
        return out;
    }

    state_ = SessionRunState::Finalizing;
    ProjectionSourceWatermark wm;
    QString refErr;
    if (!source_->refresh(&wm, &refErr)) {
        state_ = wm.hasConflict ? SessionRunState::Conflict : SessionRunState::Failed;
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = refErr;
        writeStateFile(refErr);
        return out;
    }

    const FinalManifestVerification mv = source_->verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    if (!mv.ok || !mv.publishable) {
        state_ = (mv.finalState == SessionRunState::Completed) ? SessionRunState::Failed : mv.finalState;
        out.ok = mv.ok;
        out.publishable = false;
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = mv.errorText;
        writeStateFile(mv.errorText);
        return out;
    }

    // Ensure B-side auto-COR is solved & locked before publishing official result
    const int nPlanned = header_.plannedProjectionCount;
    const bool needsCorRetry =
        (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage) ||
        (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence &&
         wm.committedContiguousCount > progress_.corRecord.lastAttemptedContiguousView);
    if (needsCorRetry) {
        QString corErr;
        if (!trySolveAutoCorIfReady(wm.committedContiguousCount, cancelFlag, &corErr)) {
            state_ = SessionRunState::Failed;
            out.state = state_;
            out.errorText = corErr;
            return out;
        }
    }
    if (state_ == SessionRunState::MemoryInsufficient) {
        out.ok = true;
        out.publishable = false;
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = progress_.corRecord.note;
        writeStateFile(out.errorText);
        return out;
    }
    if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
        progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
        state_ = SessionRunState::WaitingForCor;
        out.ok = true;
        out.publishable = false;
        out.state = state_;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = progress_.corRecord.note.isEmpty()
                            ? QStringLiteral("Auto-COR did not converge with sufficient confidence")
                            : progress_.corRecord.note;
        writeStateFile(out.errorText);
        return out;
    }

    // Strict Stage-2 gate: NEVER publish official results while requiresFullRecompute is pending!
    if (pendingWork_.requiresFullRecompute) {
        if (!options_.executeDeferredStage2InFinalize) {
            // Flush preview accumulation if desired, but strictly forbid official publication!
            if (progress_.processedUpToIndex < nPlanned) {
                std::vector<int> residentSlabs;
                for (const auto &sp : slabs_) {
                    if (sp.resident) residentSlabs.push_back(sp.slabIndex);
                }
                QString bErr;
                accumulateViewBatchIntoSlabs(progress_.processedUpToIndex + 1, nPlanned, true,
                                             residentSlabs, cancelFlag, &bErr);
                progress_.processedUpToIndex = nPlanned;
            }
            state_ = SessionRunState::PendingRecompute;
            out.ok = true;
            out.publishable = false;
            out.stage2Completed = false;
            out.state = state_;
            out.progress = progress_;
            out.pendingWork = pendingWork_;
            out.errorText = QStringLiteral("Pending Stage-2 full-scan artifact recompute (%1); preview only, not publishable")
                                .arg(pendingWork_.deferredArtifacts.join(QStringLiteral(", ")));
            writeStateFile(out.errorText);
            return out;
        }

        // Execute actual full-scan Stage-2 artifact pipeline (RAR / DualMaterial iBHC / FS-MAR / NMAR)
        QString s2Err;
        if (!executeDeferredStage2Recompute(cancelFlag, &s2Err)) {
            if (state_ == SessionRunState::MemoryInsufficient) {
                out.ok = true;
                out.publishable = false;
                out.stage2Completed = false;
                out.state = SessionRunState::MemoryInsufficient;
                out.progress = progress_;
                out.pendingWork = pendingWork_;
                out.errorText = s2Err;
                writeStateFile(s2Err);
                return out;
            }
            state_ = SessionRunState::Failed;
            out.ok = false;
            out.publishable = false;
            out.stage2Completed = false;
            out.state = state_;
            out.progress = progress_;
            out.pendingWork = pendingWork_;
            out.errorText = s2Err;
            writeStateFile(s2Err);
            return out;
        }
        progress_.processedUpToIndex = nPlanned;
        progress_.completedSlabs = static_cast<int>(slabs_.size());
        pendingWork_.requiresFullRecompute = false;
        pendingWork_.deferredArtifacts.clear();
        pendingWork_.pendingSlabIndices.clear();
        out.triggeredBackfillOrRecompute = true;
        out.stage2Completed = true;
        out.reusedIncrementalWork = false;
    } else {
        // Flush any remaining tail views (including the 1-view lookahead endpoint N) into resident slabs
        if (progress_.processedUpToIndex < nPlanned) {
            std::vector<int> residentSlabs;
            for (const auto &sp : slabs_) {
                if (sp.resident) residentSlabs.push_back(sp.slabIndex);
            }
            QString bErr;
            if (!accumulateViewBatchIntoSlabs(progress_.processedUpToIndex + 1, nPlanned, true,
                                              residentSlabs, cancelFlag, &bErr)) {
                state_ = SessionRunState::Failed;
                out.state = state_;
                out.errorText = bErr;
                return out;
            }
            progress_.reusableOfficialViewsCommitted += (nPlanned - progress_.processedUpToIndex);
            progress_.processedUpToIndex = nPlanned;
            if (progress_.corRecord.replayInProgress) {
                progress_.corRecord.replayCompletedViews = nPlanned;
                progress_.corRecord.replayInProgress = false;
            }
            if (progress_.corRecord.replayTriggered) {
                out.triggeredBackfillOrRecompute = true;
            }
        }

        // Backfill non-resident slabs (deferred due to VRAM/RAM budget) WITHOUT discarding resident slabs!
        if (!pendingWork_.pendingSlabIndices.isEmpty()) {
            out.triggeredBackfillOrRecompute = true;
            for (const int slabIdx : pendingWork_.pendingSlabIndices) {
                QString bErr;
                if (!accumulateViewBatchIntoSlabs(1, nPlanned, true, {slabIdx}, cancelFlag, &bErr)) {
                    state_ = SessionRunState::Failed;
                    out.state = state_;
                    out.errorText = bErr;
                    return out;
                }
            }
        }

        progress_.completedSlabs = static_cast<int>(slabs_.size());
        out.reusedIncrementalWork = (progress_.reusableOfficialViewsCommitted > 0);
    }

    // Export official slices + metadata if outputDir is configured
    if (!options_.exportOpts.outputDir.trimmed().isEmpty()) {
        QDir().mkpath(options_.exportOpts.outputDir);
        const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
        float fMin = 0.0f, fMax = 1.0f;
        bool hasVal = false;
        for (const auto &sp : slabs_) {
            for (float v : sp.accumVolume) {
                if (!std::isfinite(v)) continue;
                if (!hasVal) { fMin = fMax = v; hasVal = true; }
                else { fMin = std::min(fMin, v); fMax = std::max(fMax, v); }
            }
        }
        if (!hasVal || fMax <= fMin + 1e-9f) { fMin = 0.0f; fMax = 1.0f; }
        out.quantizationFloatMin = fMin;
        out.quantizationFloatMax = fMax;

        int written = 0;
        for (const auto &sp : slabs_) {
            for (int lz = 0; lz < sp.zCount; ++lz) {
                const int iz = sp.zStart + lz;
                const float *slicePtr = sp.accumVolume.data() + static_cast<std::size_t>(lz) * sliceN;
                const QString fname = QStringLiteral("%1_%2.tif")
                                          .arg(options_.exportOpts.filePrefix)
                                          .arg(iz, 4, 10, QLatin1Char('0'));
                const QString path = QDir(options_.exportOpts.outputDir).filePath(fname);
                QString wErr;
                const bool ok = (options_.exportOpts.bitDepth == OutputBitDepth::Float32)
                                    ? helical::saveSliceTiffFloat32(path, slicePtr, nx_, ny_, geom_.voxelWidthMm, &wErr)
                                    : helical::saveSliceTiffUInt16(path, slicePtr, nx_, ny_, fMin, fMax, geom_.voxelWidthMm, &wErr);
                if (!ok) {
                    state_ = SessionRunState::Failed;
                    out.state = state_;
                    out.errorText = wErr;
                    return out;
                }
                ++written;
            }
        }
        out.exportedSlices = written;

        const QString metaPath = QDir(options_.exportOpts.outputDir).filePath(QStringLiteral("recon_metadata.json"));
        QJsonObject meta;
        meta.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        meta.insert(QStringLiteral("runId"), header_.runId);
        meta.insert(QStringLiteral("geomCalibVersion"), header_.geomCalibVersion);
        meta.insert(QStringLiteral("scanSessionSha256"), mv.computedSessionSha256);
        meta.insert(QStringLiteral("committedLogSha256"), mv.computedCanonicalIndexSha256);
        meta.insert(QStringLiteral("txCenterMm"), geom_.txOffset.txCenterMm);
        meta.insert(QStringLiteral("txActualMm"), geom_.txOffset.txActualMm);
        meta.insert(QStringLiteral("effectiveTauMm"), geom_.txOffset.effectiveTauMm());
        meta.insert(QStringLiteral("reusedIncrementalViews"), progress_.reusableOfficialViewsCommitted);
        meta.insert(QStringLiteral("stage2Completed"), out.stage2Completed);
        meta.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
        meta.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
        meta.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
        meta.insert(QStringLiteral("effectiveUCorPx"), geom_.uCorPx);
        meta.insert(QStringLiteral("reusedProvisionalAccumulation"), progress_.corRecord.reusedProvisionalAccumulation);
        meta.insert(QStringLiteral("replayTriggered"), progress_.corRecord.replayTriggered);
        meta.insert(QStringLiteral("bitDepth"), options_.exportOpts.bitDepth == OutputBitDepth::Float32 ? 32 : 16);
        meta.insert(QStringLiteral("quantizationFloatMin"), static_cast<double>(fMin));
        meta.insert(QStringLiteral("quantizationFloatMax"), static_cast<double>(fMax));
        meta.insert(QStringLiteral("publishable"), true);
        meta.insert(QStringLiteral("exportedSlices"), written);
        QSaveFile mf(metaPath);
        if (mf.open(QIODevice::WriteOnly)) {
            mf.write(QJsonDocument(meta).toJson(QJsonDocument::Indented));
            mf.commit();
            out.metadataJsonPath = metaPath;
        }
    }

    state_ = SessionRunState::Completed;
    writeStateFile(QStringLiteral("Finalized and verified publishable"));
    out.ok = true;
    out.publishable = true;
    out.confirmedHistoricalCor = makeVerifiedHistoricalCorRecord(header_, progress_.corRecord, true);
    out.state = state_;
    out.progress = progress_;
    out.pendingWork = pendingWork_;
    return out;
}

void LeapIncrementalReconSession::abort(const QString &reason) {
    state_ = SessionRunState::Aborted;
    writeStateFile(QStringLiteral("Aborted: %1").arg(reason));
}

} // namespace ct::recon
