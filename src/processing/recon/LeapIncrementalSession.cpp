#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapReconInternal.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconCoordTransform.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionCheckpoint.h"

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

bool LeapIncrementalReconSession::open(std::shared_ptr<IProjectionSource> source,
                                       const ReconRoiBox &roi,
                                       const IncrementalSessionOptions &options,
                                       QString *error) {
    source_ = std::move(source);
    roi_ = roi;
    options_ = options;
    storeState(SessionRunState::Idle);
    progress_ = {};
    pendingWork_ = {};
    slabs_.clear();
    darkField_.clear();
    flatField_.clear();
    pauseRequested_.store(false, std::memory_order_release);
    pauseStatus_ = {};
    stage2CompletedSlabCount_ = 0;
    exportedSliceCount_ = 0;
    exportFloatMin_ = 0.0f;
    exportFloatMax_ = 1.0f;

    if (!source_) {
        if (error) *error = QStringLiteral("Null projection source");
        storeState(SessionRunState::Failed);
        return false;
    }
    header_ = source_->header();
    if (!header_.valid) {
        if (error) *error = QStringLiteral("Projection source has invalid session header");
        storeState(SessionRunState::Failed);
        return false;
    }
    if (header_.modality != ReconModality::ConeBeam) {
        if (error) *error = QStringLiteral("LeapIncrementalReconSession requires ConeBeam / TxOffsetCBCT modality");
        storeState(SessionRunState::Failed);
        return false;
    }

    geom_ = header_.toBaseReconGeometry();
    geom_.filterKernel = options_.filterKernel;
    geom_.projectorModel = options_.projectorModel;
    geom_.shortScanMode = options_.shortScanMode;
    if (std::isfinite(options_.voxelWidthOverrideMm) && options_.voxelWidthOverrideMm > 1e-6) {
        geom_.voxelWidthMm = options_.voxelWidthOverrideMm;
        geom_.voxelHeightMm = (std::isfinite(options_.voxelHeightOverrideMm) && options_.voxelHeightOverrideMm > 1e-6)
                                  ? options_.voxelHeightOverrideMm : options_.voxelWidthOverrideMm;
    } else if (std::isfinite(options_.voxelHeightOverrideMm) && options_.voxelHeightOverrideMm > 1e-6) {
        geom_.voxelHeightMm = options_.voxelHeightOverrideMm;
    }

    nx_ = roi_.nx(geom_.voxelWidthMm);
    ny_ = roi_.ny(geom_.voxelWidthMm);
    totalNz_ = roi_.nz(geom_.voxelHeightMm);
    if (nx_ <= 0 || ny_ <= 0 || totalNz_ <= 0) {
        if (error) *error = QStringLiteral("Invalid ROI dimensions for incremental CBCT session");
        storeState(SessionRunState::Failed);
        return false;
    }

    if (!source_->loadFrozenDarkField(&darkField_, error)) {
        storeState(SessionRunState::Failed);
        return false;
    }
    if (!source_->loadFrozenFlatField(&flatField_, error)) {
        storeState(SessionRunState::Failed);
        return false;
    }

    const int nPlanned = header_.plannedProjectionCount;
    const double spanAbs = std::abs(header_.plannedAngularSpanDeg);
    closed360Seam_ = (nPlanned >= 3 && std::abs(spanAbs - 360.0) <= 0.5 &&
                      header_.projsPerTurn > 0 && nPlanned == header_.projsPerTurn + 1);
    plannedStepDeg_ = spanAbs / static_cast<double>(std::max(1, closed360Seam_ ? (nPlanned - 1) : nPlanned));
    alignedStartAngleDeg_ = header_.plannedStartAngleDeg; view1AccumulatedClosedSeam_ = -1;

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
    geom_.centerPolicy = options_.centerPolicy;
    if (!configureSessionInitialCorState(header_, options_, &progress_.corRecord, &geom_.uCorPx, &geom_.vCenterPx, error)) {
        storeState(SessionRunState::Failed);
        return false;
    }
    evaluatePendingWork();

    if (!checkOrPersistRestartState(error) || !tryRestoreCheckpointOnOpen(error)) {
        return false;
    }

    QString scaleDiag;
    if (!header_.hasValidIntensityScale(&scaleDiag)) {
        pendingWork_.missingCalibrationScale = true;
        pendingWork_.reasons.push_back(scaleDiag);
        storeState(SessionRunState::WaitingForCalibrationScale);
        writeStateFile(scaleDiag);
        return true;
    }

    storeState((progress_.corRecord.status == CorSolveStatus::WaitingForCoverage)
                   ? SessionRunState::WaitingForCor
                   : SessionRunState::Active);
    writeStateFile(QStringLiteral("Session opened"));
    return true;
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
    const SessionRunState initState = loadState();
    const auto setStepRes = [&](bool ok, const QString &err = QString()) {
        res.ok = ok;
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        if (!err.isEmpty()) res.errorText = err;
        return res;
    };
    if (initState == SessionRunState::Paused || initState == SessionRunState::Completed) return setStepRes(true);
    if (initState == SessionRunState::WaitingForCalibrationScale) {
        source_->refresh(&res.watermark, nullptr);
        return setStepRes(true, QStringLiteral("Waiting for calibrationScale.effectiveAirI0 (> 0)"));
    }
    if (isTerminalState(initState)) {
        return setStepRes(false, QStringLiteral("Session is in terminal state: %1").arg(sessionRunStateToString(initState)));
    }

    QString refErr;
    if (!source_->refresh(&res.watermark, &refErr)) {
        finalizeTerminalStateLocked(res.watermark.hasConflict ? SessionRunState::Conflict : SessionRunState::Failed);
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = refErr;
        writeStateFile(refErr);
        return res;
    }

    if (res.watermark.finalManifestPresent &&
        (res.watermark.finalManifestState == SessionRunState::Aborted ||
         res.watermark.finalManifestState == SessionRunState::Failed)) {
        finalizeTerminalStateLocked(res.watermark.finalManifestState);
        res.ok = true;
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        writeStateFile(QStringLiteral("Scan aborted/failed by acquisition"));
        return res;
    }

    hasUnverifiedPoses_ = (res.watermark.untrustedPoseCount > 0 || res.watermark.outOfTolerancePoseCount > 0);
    if (!options_.allowUnverifiedPreview && hasUnverifiedPoses_) {
        res.ok = false;
        res.state = loadState();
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
            res.state = loadState();
            res.progress = progress_;
            res.pendingWork = pendingWork_;
            res.errorText = corErr;
            return res;
        }
        if (loadState() == SessionRunState::MemoryInsufficient) {
            res.ok = true;
            res.state = loadState();
            res.progress = progress_;
            res.pendingWork = pendingWork_;
            res.errorText = progress_.corRecord.note;
            return res;
        }
        if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
            progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
            tryTransitionState(SessionRunState::Active, SessionRunState::WaitingForCor);
        }
    }
    const SessionRunState postCorState = loadState();
    if (postCorState == SessionRunState::MemoryInsufficient || postCorState == SessionRunState::Paused) {
        res.ok = true;
        res.state = postCorState;
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        if (postCorState == SessionRunState::MemoryInsufficient) res.errorText = progress_.corRecord.note;
        return res;
    }

    const bool corUnconfirmed =
        (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
         progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
    if (corUnconfirmed && !options_.enableProvisionalPreviewBeforeCor) {
        res.ok = true;
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        if (progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
            res.errorText = progress_.corRecord.note;
        }
        return res;
    }

    const int readyUpTo = (kContig >= nPlanned) ? nPlanned : std::max(0, kContig - 1);
    const int firstNew = progress_.processedUpToIndex + 1;

    if (pauseRequested_.load(std::memory_order_acquire) && readyUpTo < firstNew) {
        QString parkErr;
        const bool parked = parkAtSafeBoundary(
            SessionExecutionPhase::IncrementalBatch, ResumeGranularity::InPlaceViewBatch,
            QStringLiteral("Paused cleanly at view boundary %1/%2").arg(progress_.processedUpToIndex).arg(nPlanned), &parkErr);
        return setStepRes(parked, parkErr);
    }

    if (readyUpTo >= firstNew) {
        std::vector<int> residentSlabs;
        for (const auto &sp : slabs_) {
            if (sp.resident) residentSlabs.push_back(sp.slabIndex);
        }
        if (progress_.corRecord.replayInProgress) {
            progress_.corRecord.replayTotalViews = std::max(progress_.corRecord.replayTotalViews, readyUpTo);
        }
        const int unitViews = (options_.maxViewsPerIncrementalUnit > 0) ? options_.maxViewsPerIncrementalUnit : 32;
        setCurrentPhase(SessionExecutionPhase::IncrementalBatch, false);
        int cur = firstNew;
        while (cur <= readyUpTo) {
            if (pauseRequested_.load(std::memory_order_acquire)) {
                QString parkErr;
                const bool parked = parkAtSafeBoundary(
                    SessionExecutionPhase::IncrementalBatch, ResumeGranularity::InPlaceViewBatch,
                    QStringLiteral("Paused at view boundary %1/%2").arg(progress_.processedUpToIndex).arg(nPlanned), &parkErr);
                return setStepRes(parked, parkErr);
            }
            const int uEnd = std::min(readyUpTo, cur + unitViews - 1);
            const bool flushFinal = (uEnd == nPlanned);
            QString bErr;
            if (!accumulateViewBatchIntoSlabs(cur, uEnd, flushFinal, residentSlabs, cancelFlag, &bErr)) {
                setCurrentPhase(SessionExecutionPhase::Idle, false);
                return setStepRes(false, bErr);
            }
            const int delta = uEnd - cur + 1;
            progress_.processedUpToIndex = uEnd;
            if (!corUnconfirmed && !pendingWork_.requiresFullRecompute && !hasUnverifiedPoses_) {
                progress_.reusableOfficialViewsCommitted += delta;
            }
            if (progress_.corRecord.replayInProgress) {
                progress_.corRecord.replayCompletedViews = uEnd;
                if (uEnd >= readyUpTo) progress_.corRecord.replayInProgress = false;
            }
            res.newlyProcessedViews += delta;
            saveCurrentCheckpoint(SessionExecutionPhase::IncrementalBatch, ResumeGranularity::InPlaceViewBatch, loadState());
            cur = uEnd + 1;
            if (pauseRequested_.load(std::memory_order_acquire) && cur <= readyUpTo) {
                QString parkErr;
                const bool parked = parkAtSafeBoundary(
                    SessionExecutionPhase::IncrementalBatch, ResumeGranularity::InPlaceViewBatch,
                    QStringLiteral("Paused after completing safe batch through view %1/%2")
                        .arg(progress_.processedUpToIndex)
                        .arg(nPlanned),
                    &parkErr);
                return setStepRes(parked, parkErr);
            }
        }
        setCurrentPhase(SessionExecutionPhase::Idle, false);
        writeStateFile(corUnconfirmed
                           ? QStringLiteral("Provisional preview accumulated views 1..%1 (%2)")
                                 .arg(readyUpTo)
                                 .arg(corCenterSourceToString(progress_.corRecord.centerSource))
                           : QStringLiteral("Accumulated views 1..%1").arg(readyUpTo));
    }

    res.ok = true;
    res.state = loadState();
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
            out.isProvisional = corPending || pendingWork_.requiresFullRecompute || hasUnverifiedPoses_ ||
                                !header_.stationCalibrated ||
                                (progress_.processedUpToIndex < header_.plannedProjectionCount);
            const bool isFinal = (loadState() == SessionRunState::Completed &&
                                  progress_.processedUpToIndex == header_.plannedProjectionCount &&
                                  header_.stationCalibrated &&
                                  !pendingWork_.requiresFullRecompute && !corPending && !hasUnverifiedPoses_);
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
    const SessionRunState initState = loadState();
    if (initState == SessionRunState::WaitingForCalibrationScale ||
        initState == SessionRunState::MemoryInsufficient ||
        initState == SessionRunState::Paused) {
        out.ok = true;
        out.publishable = false;
        out.state = initState;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = (initState == SessionRunState::Paused)
                            ? QStringLiteral("Session is paused; resume before finalizing")
                            : (initState == SessionRunState::MemoryInsufficient)
                                  ? QStringLiteral("Cannot publish: memory budget insufficient (%1)").arg(progress_.corRecord.note)
                                  : QStringLiteral("Cannot publish: missing calibrationScale.effectiveAirI0 for CorrectedCounts");
        return out;
    }
    if (initState == SessionRunState::Aborted || initState == SessionRunState::Conflict) {
        out.state = initState;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = QStringLiteral("Cannot finalize session in state %1").arg(sessionRunStateToString(initState));
        return out;
    }

    if (initState != SessionRunState::Pausing) {
        tryTransitionState(initState, SessionRunState::Finalizing);
    }
    ProjectionSourceWatermark wm;
    QString refErr;
    if (!source_->refresh(&wm, &refErr)) {
        finalizeTerminalStateLocked(wm.hasConflict ? SessionRunState::Conflict : SessionRunState::Failed);
        out.state = loadState();
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = refErr;
        writeStateFile(refErr);
        return out;
    }

    const FinalManifestVerification mv = source_->verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    if (!mv.ok || !mv.publishable) {
        finalizeTerminalStateLocked((mv.finalState == SessionRunState::Completed) ? SessionRunState::Failed : mv.finalState);
        out.ok = mv.ok;
        out.publishable = false;
        out.state = loadState();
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
            finalizeTerminalStateLocked(SessionRunState::Failed);
            out.state = loadState();
            out.errorText = corErr;
            return out;
        }
    }
    const SessionRunState postCorState = loadState();
    if (postCorState == SessionRunState::MemoryInsufficient || postCorState == SessionRunState::Paused) {
        out.ok = true;
        out.publishable = false;
        out.state = postCorState;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = (postCorState == SessionRunState::Paused) ? QStringLiteral("Paused during Auto-COR probe") : progress_.corRecord.note;
        return out;
    }
    if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
        progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
        storeState(SessionRunState::WaitingForCor);
        out.ok = true;
        out.publishable = false;
        out.state = loadState();
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = progress_.corRecord.note.isEmpty()
                            ? QStringLiteral("Auto-COR did not converge with sufficient confidence")
                            : progress_.corRecord.note;
        writeStateFile(out.errorText);
        return out;
    }

    // Recompute ROI/TX coverage & final measured angular integrity using locked COR/V before any official publish.
    QString covErr;
    if (!evaluateOfficialPublishCoverage(header_, geom_.uCorPx, roi_, &out.coverage, &covErr, source_.get(), geom_.vCenterPx)) {
        finalizeTerminalStateLocked(SessionRunState::Failed);
        out.ok = false;
        out.publishable = false;
        out.state = loadState();
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = covErr;
        writeStateFile(covErr);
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
            storeState(SessionRunState::PendingRecompute);
            out.ok = true;
            out.publishable = false;
            out.stage2Completed = false;
            out.state = loadState();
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
            const SessionRunState s2St = loadState();
            if (s2St == SessionRunState::MemoryInsufficient || s2St == SessionRunState::Paused) {
                out.ok = true;
                out.publishable = false;
                out.stage2Completed = false;
                out.state = s2St;
                out.progress = progress_;
                out.pendingWork = pendingWork_;
                out.errorText = s2Err;
                return out;
            }
            finalizeTerminalStateLocked(SessionRunState::Failed);
            out.ok = false;
            out.publishable = false;
            out.stage2Completed = false;
            out.state = loadState();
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
        // Authoritative full-scan closed-360 seam reconciliation: compare against actual provenance baked into view #1.
        if (nPlanned >= 3 && std::abs(std::abs(header_.plannedAngularSpanDeg) - 360.0) <= 0.5) {
            CommittedProjectionRecord rFirst, rLast;
            if (source_->readProjectionRecord(1, &rFirst, nullptr) && source_->readProjectionRecord(nPlanned, &rLast, nullptr)) {
                const bool authClosed = (header_.projsPerTurn > 0 && nPlanned == header_.projsPerTurn + 1) ||
                    isClosed360SeamFromAngles(nPlanned, header_.plannedAngularSpanDeg,
                                              rFirst.cumulativeAngleDeg, rLast.cumulativeAngleDeg, nPlanned);
                const int expectedView1Seam = authClosed ? 1 : 0;
                if (progress_.processedUpToIndex > 0 && view1AccumulatedClosedSeam_ != expectedView1Seam) {
                    for (auto &sp : slabs_) { if (sp.resident) sp.accumVolume.assign(static_cast<std::size_t>(sp.zCount) * ny_ * nx_, 0.0f); }
                    progress_.processedUpToIndex = 0; progress_.reusableOfficialViewsCommitted = 0;
                    view1AccumulatedClosedSeam_ = -1; out.triggeredBackfillOrRecompute = true;
                }
                closed360Seam_ = authClosed;
                plannedStepDeg_ = authClosed ? (360.0 / static_cast<double>(nPlanned - 1)) : (360.0 / static_cast<double>(nPlanned));
            }
        }
        // Flush any remaining tail views (including the 1-view lookahead endpoint N) into resident slabs
        if (progress_.processedUpToIndex < nPlanned) {
            std::vector<int> residentSlabs;
            for (const auto &sp : slabs_) {
                if (sp.resident) residentSlabs.push_back(sp.slabIndex);
            }
            QString bErr;
            if (!accumulateViewBatchIntoSlabs(progress_.processedUpToIndex + 1, nPlanned, true,
                                              residentSlabs, cancelFlag, &bErr)) {
                finalizeTerminalStateLocked(SessionRunState::Failed);
                out.state = loadState();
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
                if (pauseRequested_.load(std::memory_order_acquire)) {
                    QString parkErr;
                    const bool parked = parkAtSafeBoundary(
                        SessionExecutionPhase::IncrementalBatch, ResumeGranularity::InPlaceSlabBoundary,
                        QStringLiteral("Paused before backfilling deferred slab #%1").arg(slabIdx), &parkErr);
                    out.ok = parked;
                    out.publishable = false;
                    out.state = loadState();
                    out.progress = progress_;
                    out.pendingWork = pendingWork_;
                    if (!parked) out.errorText = parkErr;
                    return out;
                }
                QString bErr;
                if (!accumulateViewBatchIntoSlabs(1, nPlanned, true, {slabIdx}, cancelFlag, &bErr)) {
                    finalizeTerminalStateLocked(SessionRunState::Failed);
                    out.state = loadState();
                    out.errorText = bErr;
                    return out;
                }
            }
        }

        progress_.completedSlabs = static_cast<int>(slabs_.size());
        out.reusedIncrementalWork = (progress_.reusableOfficialViewsCommitted > 0);
    }

    // Export official slices + metadata if outputDir is configured (with disk verification & cooperative pause)
    if (!options_.exportOpts.outputDir.trimmed().isEmpty()) {
        std::vector<SessionExportSliceRef> exportRefs;
        exportRefs.reserve(slabs_.size());
        for (const auto &sp : slabs_) {
            exportRefs.push_back({sp.zStart, sp.zCount, &sp.accumVolume});
        }
        setCurrentPhase(SessionExecutionPhase::FinalExport, false);
        QString expErr;
        const auto expOutcome = exportAndVerifySessionSlices(
            options_.exportOpts.outputDir, options_.exportOpts, nx_, ny_, totalNz_, geom_.voxelWidthMm,
            exportRefs, &exportedSliceCount_, &exportFloatMin_, &exportFloatMax_, &pauseRequested_,
            [&](int exportedSoFar, QString *pErr) {
                return parkAtSafeBoundary(
                    SessionExecutionPhase::FinalExport, ResumeGranularity::InPlaceSlabBoundary,
                    QStringLiteral("Paused during final TIFF export after %1/%2 slices").arg(exportedSoFar).arg(totalNz_),
                    pErr);
            },
            &expErr);
        out.quantizationFloatMin = exportFloatMin_;
        out.quantizationFloatMax = exportFloatMax_;
        out.exportedSlices = exportedSliceCount_;
        if (expOutcome == SessionExportOutcome::Paused) {
            out.ok = true;
            out.publishable = false;
            out.state = loadState();
            out.progress = progress_;
            out.pendingWork = pendingWork_;
            return out;
        }
        if (expOutcome != SessionExportOutcome::Completed) {
            setCurrentPhase(SessionExecutionPhase::Idle, false);
            finalizeTerminalStateLocked(SessionRunState::Failed);
            out.ok = false;
            out.publishable = false;
            out.state = loadState();
            out.progress = progress_;
            out.pendingWork = pendingWork_;
            out.errorText = expErr;
            return out;
        }
        const float fMin = exportFloatMin_;
        const float fMax = exportFloatMax_;
        const int written = exportedSliceCount_;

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
        meta.insert(QStringLiteral("txEffectiveTauMm"), geom_.txOffset.effectiveTauMm());
        meta.insert(QStringLiteral("offsetScan"), geom_.offsetScan);
        meta.insert(QStringLiteral("rotationAxisInsideRoi"), out.coverage.rotationAxisInsideRoi);
        meta.insert(QStringLiteral("txOverlapPx"), out.coverage.txOverlapPx);
        meta.insert(QStringLiteral("reusedIncrementalViews"), progress_.reusableOfficialViewsCommitted);
        meta.insert(QStringLiteral("stage2Completed"), out.stage2Completed);
        meta.insert(QStringLiteral("centerPolicy"), reconCenterPolicyToString(options_.centerPolicy));
        meta.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
        meta.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
        meta.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
        meta.insert(QStringLiteral("effectiveUCorPx"), geom_.uCorPx);
        meta.insert(QStringLiteral("effectiveVCenterPx"), geom_.vCenterPx);
        meta.insert(QStringLiteral("voxelWidthMm"), geom_.voxelWidthMm);
        meta.insert(QStringLiteral("voxelHeightMm"), geom_.voxelHeightMm);
        meta.insert(QStringLiteral("sliceWidth"), nx_);
        meta.insert(QStringLiteral("sliceHeight"), ny_);
        meta.insert(QStringLiteral("projectorModel"), static_cast<int>(geom_.projectorModel));
        meta.insert(QStringLiteral("shortScanMode"), static_cast<int>(geom_.shortScanMode));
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

    finalizeTerminalStateLocked(SessionRunState::Completed);
    clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
    writeStateFile(QStringLiteral("Finalized and verified publishable"));
    out.ok = true;
    out.publishable = true;
    out.confirmedHistoricalCor = makeVerifiedHistoricalCorRecord(header_, progress_.corRecord, true);
    out.state = loadState();
    out.progress = progress_;
    out.pendingWork = pendingWork_;
    return out;
}

} // namespace ct::recon
