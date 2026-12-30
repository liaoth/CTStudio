#include "processing/recon/HelicalIncrementalSession.h"

#include "processing/helical/HelicalCudaBridge.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalScheduler.h"
#include "processing/recon/ReconCoordTransform.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconSessionCheckpoint.h"

#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

void computeFixedGlobalHelicalSlabWindow(const ReconSessionHeader &header,
                                         const helical::HelicalGeometryParams &hp,
                                         const ReconRoiBox &roi,
                                         double slabZMinMm,
                                         double slabZMaxMm,
                                         int *outReqLo1Based,
                                         int *outReqHi1Based) {
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double fovRadius = std::max(1.0, std::hypot(maxAbsX, maxAbsY));
    const double halfFan = std::asin(std::clamp(fovRadius / std::max(1.0, hp.sodMm), 0.01, 0.92));
    const int piMargin =
        static_cast<int>(std::ceil((0.5 * kPi + halfFan) / (2.0 * kPi) * static_cast<double>(std::max(1, hp.projsPerTurn)))) + 16;

    const int nPlanned = std::max(2, header.plannedProjectionCount);
    const double dz = std::max(1e-9, hp.dzPerFrameMm());
    const double dirSign = (hp.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double kRef0 = (header.helical.zReferenceConvention == ZReferenceConvention::FirstFrame)
                             ? 0.0
                             : (0.5 * static_cast<double>(nPlanned));
    const double kA = dirSign * slabZMinMm / dz + kRef0;
    const double kB = dirSign * slabZMaxMm / dz + kRef0;
    const int lo0 = std::clamp(static_cast<int>(std::floor(std::min(kA, kB))) - piMargin, 0, nPlanned - 2);
    const int hi0 = std::clamp(static_cast<int>(std::ceil(std::max(kA, kB))) + piMargin, lo0, nPlanned - 2);
    *outReqLo1Based = lo0 + 1;
    *outReqHi1Based = hi0 + 1;
}

} // namespace

bool HelicalIncrementalReconSession::open(std::shared_ptr<IProjectionSource> source,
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
    if (!header_.valid || header_.modality != ReconModality::Helical) {
        if (error) *error = QStringLiteral("HelicalIncrementalReconSession requires valid HelicalCBCT session header");
        storeState(SessionRunState::Failed);
        return false;
    }

    ReconGeometry g = header_.toBaseReconGeometry();
    if (std::isfinite(options_.voxelWidthOverrideMm) && options_.voxelWidthOverrideMm > 1e-6) {
        g.voxelWidthMm = options_.voxelWidthOverrideMm;
        g.voxelHeightMm = (std::isfinite(options_.voxelHeightOverrideMm) && options_.voxelHeightOverrideMm > 1e-6)
                              ? options_.voxelHeightOverrideMm : options_.voxelWidthOverrideMm;
    } else if (std::isfinite(options_.voxelHeightOverrideMm) && options_.voxelHeightOverrideMm > 1e-6) {
        g.voxelHeightMm = options_.voxelHeightOverrideMm;
    }
    hParams_ = g.toHelicalParams();
    hParams_.totalFrames = header_.plannedProjectionCount;
    hParams_.projsPerTurn = std::max(1, header_.projsPerTurn);
    hParams_.pitchMmPerTurn = header_.helical.plannedPitchMmPerTurn;
    hParams_.turns = header_.helical.plannedTurns;
    hParams_.helicalDir = header_.helical.helicalDir;
    hParams_.uCorPx = header_.detector.effectiveCenterColPx();
    hParams_.vCenterPx = header_.detector.principalPointOutputY;
    hParams_.verticalFlip = false;
    if (!configureSessionInitialCorState(header_, options_, &progress_.corRecord, &hParams_.uCorPx, &hParams_.vCenterPx, error)) {
        storeState(SessionRunState::Failed);
        return false;
    }
    hParams_.bhcEnabled = options_.artifacts.bhc.enabled &&
                          (options_.artifacts.bhc.method == BeamHardeningMethod::SingleMaterialPoly ||
                           options_.artifacts.bhc.method == BeamHardeningMethod::LeapBHC);
    resolveEffectiveBhcPolyCoeffs(options_.artifacts.bhc, hParams_.bhcPolyCoeffs);

    nx_ = roi_.nx(hParams_.voxelSizeMm);
    ny_ = roi_.ny(hParams_.voxelSizeMm);
    totalNz_ = roi_.nz(hParams_.voxelSizeMm);
    if (nx_ <= 0 || ny_ <= 0 || totalNz_ <= 0) {
        if (error) *error = QStringLiteral("Invalid ROI dimensions for incremental Helical session");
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

    const helical::HardwareCaps caps = helical::probeHardwareCaps();
    const helical::HelicalRoiBox hRoi{roi_.xMinMm, roi_.xMaxMm, roi_.yMinMm, roi_.yMaxMm, roi_.zMinMm, roi_.zMaxMm};
    const helical::HardwareSchedule sched =
        helical::computeHardwareSchedule(caps, hParams_, hRoi, options_.hardwareProfile, {}, options_.exportOpts.bitDepth);
    useGpu_ = false; // Use exact per-frame measured SZ/angle CPU/Katsevich path for bit-exact parity across GPU/CPU hosts
    gpuId_ = (!sched.activeGpuIds.empty()) ? sched.activeGpuIds.front() : -1;
    cpuThreads_ = std::max(1, sched.cpuWorkerThreads);

    const std::uint64_t sliceBytes = static_cast<std::uint64_t>(nx_) * static_cast<std::uint64_t>(ny_) * sizeof(float);
    int slabStep = std::clamp(sched.slabNz, 1, std::max(1, totalNz_));
    if (options_.maxResidentVolumeBytesOverride > 0 && sliceBytes > 0) {
        const int budgetSlices = std::max(1, static_cast<int>(options_.maxResidentVolumeBytesOverride / sliceBytes));
        slabStep = std::min(slabStep, budgetSlices);
    }
    int slabIdx = 0;
    for (int z0 = 0; z0 < totalNz_; z0 += slabStep, ++slabIdx) {
        HelicalSlabPlan sp;
        sp.slabIndex = slabIdx;
        sp.zStart = z0;
        sp.zCount = std::min(slabStep, totalNz_ - z0);
        const double slabZMin = roi_.zMinMm + static_cast<double>(sp.zStart) * hParams_.voxelSizeMm;
        const double slabZMax = roi_.zMinMm + static_cast<double>(sp.zStart + sp.zCount) * hParams_.voxelSizeMm;
        computeFixedGlobalHelicalSlabWindow(header_, hParams_, roi_, slabZMin, slabZMax,
                                            &sp.reqViewLo1Based, &sp.reqViewHi1Based);
        // Katsevich derivative requires right-adjacent view (kHi + 1)
        sp.reqAdjacentFrame1Based = std::min(header_.plannedProjectionCount, sp.reqViewHi1Based + 1);
        slabs_.push_back(std::move(sp));
    }

    progress_.totalSlabs = static_cast<int>(slabs_.size());
    stage2StripeDelta_.clear();
    QString artErr;
    if (!validateArtifactPipelineOptionsForModality(ReconModality::Helical, options_.artifacts, &artErr)) {
        storeState(SessionRunState::Failed);
        if (error) *error = artErr;
        return false;
    }
    if (options_.artifacts.ring.enabled && options_.artifacts.ring.method != RingRemovalMethod::None) {
        pendingWork_.deferredArtifacts.push_back(QStringLiteral("Helical RAR (full-scan median)"));
        pendingWork_.requiresFullRecompute = true;
        pendingWork_.reasons.push_back(QStringLiteral("Full-scan Helical RAR deferred to Stage-2 finalize"));
    }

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

    if (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage) {
        pendingWork_.waitingForAutoCor = true;
        pendingWork_.reasons.push_back(progress_.corRecord.note);
        storeState(SessionRunState::WaitingForCor);
        writeStateFile(progress_.corRecord.note);
        return true;
    }

    storeState(SessionRunState::Active);
    writeStateFile(QStringLiteral("Helical incremental session opened"));
    return true;
}

bool HelicalIncrementalReconSession::normalizeRawProjection(const std::vector<float> &raw,
                                                            const AppliedCorrectionsFlags &recFlags,
                                                            std::vector<float> *outAtt) const {
    if (!outAtt) return false;
    const std::size_t n = raw.size();
    outAtt->resize(n);
    if (header_.intensityDomain == IntensityDomain::LineIntegral) {
        std::memcpy(outAtt->data(), raw.data(), n * sizeof(float));
    } else if (header_.intensityDomain == IntensityDomain::NormalizedTransmission) {
        for (std::size_t i = 0; i < n; ++i) {
            (*outAtt)[i] = -std::log(std::max(raw[i], 1e-6f));
        }
    } else if (header_.intensityDomain == IntensityDomain::CorrectedCounts ||
               (header_.appliedCorrections.gainApplied || recFlags.gainApplied)) {
        const double scaleD = (header_.calibrationScale.effectiveAirI0 > 0.0)
                                  ? header_.calibrationScale.effectiveAirI0
                                  : header_.darkFlat.fixedAirI0;
        if (scaleD <= 0.0 || !std::isfinite(scaleD)) {
            return false;
        }
        const float invScale = static_cast<float>(1.0 / scaleD);
        const float zeroOff = static_cast<float>(header_.calibrationScale.zeroOffset);
        for (std::size_t i = 0; i < n; ++i) {
            const float ratio = (raw[i] - zeroOff) * invScale;
            (*outAtt)[i] = -std::log(std::max(ratio, 1e-6f));
        }
    } else {
        const bool applyDark = !header_.appliedCorrections.offsetApplied && !recFlags.offsetApplied &&
                               darkField_.size() == n;
        const bool applyFlat = !header_.appliedCorrections.gainApplied && !recFlags.gainApplied &&
                               flatField_.size() == n;
        const double fallbackScale = (header_.calibrationScale.effectiveAirI0 > 0.0)
                                         ? header_.calibrationScale.effectiveAirI0
                                         : header_.darkFlat.fixedAirI0;
        if (!applyFlat && fallbackScale <= 0.0) {
            return false;
        }
        for (std::size_t i = 0; i < n; ++i) {
            const float d = applyDark ? darkField_[i] : 0.0f;
            const float num = raw[i] - d;
            const float den = applyFlat ? std::max(1.0f, flatField_[i] - d)
                                        : std::max(1.0f, static_cast<float>(fallbackScale) - d);
            (*outAtt)[i] = -std::log(std::max(num / den, 1e-6f));
        }
    }

    if (stage2StripeDelta_.size() == n) {
        for (std::size_t i = 0; i < n; ++i) {
            (*outAtt)[i] -= stage2StripeDelta_[i];
        }
    }

    if (hParams_.bhcEnabled) {
        const double c0 = hParams_.bhcPolyCoeffs[0];
        const double c1 = hParams_.bhcPolyCoeffs[1];
        const double c2 = hParams_.bhcPolyCoeffs[2];
        for (std::size_t i = 0; i < n; ++i) {
            const double p = static_cast<double>((*outAtt)[i]);
            (*outAtt)[i] = static_cast<float>(c0 * p + c1 * p * p + c2 * p * p * p);
        }
    }

    // Match HelicalKatsevichCpu convention: horizontal flip when CCW
    if (hParams_.rotationDir == RotationDirection::CounterClockwise) {
        const int rows = hParams_.detRows;
        const int cols = hParams_.detCols;
        for (int r = 0; r < rows; ++r) {
            float *rowPtr = outAtt->data() + static_cast<std::size_t>(r) * cols;
            std::reverse(rowPtr, rowPtr + cols);
        }
    }
    return true;
}

bool HelicalIncrementalReconSession::reconstructSlab(HelicalSlabPlan &slab,
                                                     const std::atomic<bool> *cancelFlag,
                                                     QString *error) {
    const auto gridMap = makeHelicalBackprojectGridMapping(hParams_.rotationDir, roi_, ny_, hParams_.voxelSizeMm);
    const helical::HelicalRoiBox hRoi{roi_.xMinMm, roi_.xMaxMm, gridMap.bpYMinMm, gridMap.bpYMaxMm, roi_.zMinMm, roi_.zMaxMm};
    const helical::KatsevichTables tables = helical::buildKatsevichTables(hParams_, hRoi);
    slab.volume.assign(static_cast<std::size_t>(slab.zCount) * ny_ * nx_, 0.0f);
    const double slabZMin = roi_.zMinMm + static_cast<double>(slab.zStart) * hParams_.voxelSizeMm;

    std::vector<float> rawBuf, attCur, attNext, filtered;
    CommittedProjectionRecord recCur, recNext;

    if (!source_->readProjectionRecord(slab.reqViewLo1Based, &recCur, error) ||
        !source_->loadProjectionPixels(slab.reqViewLo1Based, &rawBuf, error) ||
        !normalizeRawProjection(rawBuf, recCur.appliedCorrections, &attCur)) {
        return false;
    }

    for (int idx1 = slab.reqViewLo1Based; idx1 <= slab.reqViewHi1Based; ++idx1) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Helical incremental slab cancelled");
            return false;
        }
        const int nextIdx1 = std::min(header_.plannedProjectionCount, idx1 + 1);
        if (!source_->readProjectionRecord(nextIdx1, &recNext, error) ||
            !source_->loadProjectionPixels(nextIdx1, &rawBuf, error) ||
            !normalizeRawProjection(rawBuf, recNext.appliedCorrections, &attNext)) {
            return false;
        }

        helical::filterPairKatsevichCpu(attCur.data(), attNext.data(), hParams_, tables, cpuThreads_, &filtered);
        const double angRad = gridMap.mapAngleRad(recCur.cumulativeAngleDeg);
        const double zSrc = header_.helical.sourceZFromSzMm(
            recCur.szMm, header_.plannedProjectionCount, hParams_.projsPerTurn);
        helical::backprojectViewCpu(
            filtered.data(), hParams_, angRad, zSrc, roi_.xMinMm, gridMap.bpYMinMm, slabZMin,
            hParams_.voxelSizeMm, nx_, ny_, slab.zCount, tables.uCorPx, cpuThreads_, slab.volume.data());

        attCur.swap(attNext);
        recCur = recNext;
    }
    if (gridMap.ccw) flipVolumeRowsY(slab.volume.data(), nx_, ny_, slab.zCount);

    slab.completed = true;
    return true;
}

IncrementalStepResult HelicalIncrementalReconSession::stepIncremental(const std::atomic<bool> *cancelFlag) {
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
        return setStepRes(false, QStringLiteral("Helical session is in terminal state: %1").arg(sessionRunStateToString(initState)));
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
        writeStateFile(QStringLiteral("Helical scan aborted/failed"));
        return res;
    }

    hasUnverifiedPoses_ = (res.watermark.untrustedPoseCount > 0 || res.watermark.outOfTolerancePoseCount > 0);
    if (!options_.allowUnverifiedPreview && hasUnverifiedPoses_) {
        res.ok = false;
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        res.errorText = QStringLiteral("Untrusted or out-of-tolerance helical poses rejected");
        return res;
    }

    const int kContig = res.watermark.committedContiguousCount;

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
        if (progress_.corRecord.status != CorSolveStatus::SolvedLocked) {
            tryTransitionState(SessionRunState::Active, SessionRunState::WaitingForCor);
        }
    }

    const bool corUnconfirmed =
        (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
         progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
    if (corUnconfirmed && !options_.enableProvisionalPreviewBeforeCor) {
        res.ok = true;
        res.state = loadState();
        res.progress = progress_;
        res.pendingWork = pendingWork_;
        return res;
    }

    int newlyDone = 0;
    setCurrentPhase(SessionExecutionPhase::HelicalSlab, false);
    for (auto &sp : slabs_) {
        if (sp.completed) continue;
        if (kContig >= sp.reqAdjacentFrame1Based) {
            if (pauseRequested_.load(std::memory_order_acquire)) {
                QString parkErr;
                const bool parked = parkAtSafeBoundary(
                    SessionExecutionPhase::HelicalSlab, ResumeGranularity::InPlaceSlabBoundary,
                    QStringLiteral("Helical session paused before slab #%1 (%2/%3 slabs done)")
                        .arg(sp.slabIndex)
                        .arg(progress_.completedSlabs)
                        .arg(progress_.totalSlabs),
                    &parkErr);
                res.newlyCompletedSlabs = newlyDone;
                return setStepRes(parked, parkErr);
            }
            QString sErr;
            if (!reconstructSlab(sp, cancelFlag, &sErr)) {
                setCurrentPhase(SessionExecutionPhase::Idle, false);
                return setStepRes(false, sErr);
            }
            ++newlyDone;
            ++progress_.completedSlabs;
            if (!corUnconfirmed && !pendingWork_.requiresFullRecompute && !hasUnverifiedPoses_) {
                ++progress_.reusableOfficialSlabsCompleted;
            }
            progress_.processedUpToIndex = std::max(progress_.processedUpToIndex, sp.reqAdjacentFrame1Based);
            saveCurrentCheckpoint(SessionExecutionPhase::HelicalSlab, ResumeGranularity::InPlaceSlabBoundary, loadState());
            if (pauseRequested_.load(std::memory_order_acquire)) {
                QString parkErr;
                const bool parked = parkAtSafeBoundary(
                    SessionExecutionPhase::HelicalSlab, ResumeGranularity::InPlaceSlabBoundary,
                    QStringLiteral("Helical session paused after slab #%1 (%2/%3 slabs done)")
                        .arg(sp.slabIndex)
                        .arg(progress_.completedSlabs)
                        .arg(progress_.totalSlabs),
                    &parkErr);
                res.newlyCompletedSlabs = newlyDone;
                return setStepRes(parked, parkErr);
            }
        }
    }
    setCurrentPhase(SessionExecutionPhase::Idle, false);
    if (pauseRequested_.load(std::memory_order_acquire) && loadState() != SessionRunState::Paused) {
        QString parkErr;
        if (!parkAtSafeBoundary(SessionExecutionPhase::HelicalSlab, ResumeGranularity::InPlaceSlabBoundary,
                                QStringLiteral("Helical session paused cleanly (%1/%2 slabs done)")
                                    .arg(progress_.completedSlabs)
                                    .arg(progress_.totalSlabs),
                                &parkErr)) {
            res.newlyCompletedSlabs = newlyDone;
            return setStepRes(false, parkErr);
        }
    }
    if (progress_.corRecord.replayInProgress && newlyDone > 0) {
        progress_.corRecord.replayCompletedViews = progress_.processedUpToIndex;
        progress_.corRecord.replayInProgress = false;
    }

    if (newlyDone > 0) {
        writeStateFile(QStringLiteral("Completed %1/%2 helical slabs").arg(progress_.completedSlabs).arg(progress_.totalSlabs));
    }

    res.ok = true;
    res.state = loadState();
    res.newlyCompletedSlabs = newlyDone;
    res.progress = progress_;
    res.pendingWork = pendingWork_;
    return res;
}

IncrementalPreviewSlice HelicalIncrementalReconSession::getPreviewSlice(double zMm) const {
    IncrementalPreviewSlice out;
    out.zMm = zMm;
    out.width = nx_;
    out.height = ny_;
    out.accumulatedViews = progress_.processedUpToIndex;
    out.plannedViews = header_.plannedProjectionCount;
    out.corCenterSource = progress_.corRecord.centerSource;
    out.activeUCorPx = hParams_.uCorPx;
    out.activeCorResidualPx = hParams_.uCorPx - header_.detector.principalPointOutputX;
    out.recomputeInProgress = progress_.corRecord.replayInProgress;
    out.recomputeProgress01 =
        (progress_.corRecord.replayTotalViews > 0)
            ? std::clamp(static_cast<double>(progress_.corRecord.replayCompletedViews) /
                             static_cast<double>(progress_.corRecord.replayTotalViews),
                         0.0, 1.0)
            : (progress_.corRecord.replayTriggered ? 1.0 : 0.0);
    if (totalNz_ <= 0 || slabs_.empty()) {
        out.errorText = QStringLiteral("Helical session not initialized");
        return out;
    }
    const int iz = std::clamp(
        static_cast<int>(std::floor((zMm - roi_.zMinMm) / std::max(1e-9, hParams_.voxelSizeMm))),
        0, totalNz_ - 1);
    for (const auto &sp : slabs_) {
        if (iz >= sp.zStart && iz < sp.zStart + sp.zCount) {
            if (!sp.completed) {
                out.errorText = QStringLiteral("Helical slab #%1 waiting for contiguous views 1..%2")
                                    .arg(sp.slabIndex)
                                    .arg(sp.reqAdjacentFrame1Based);
                return out;
            }
            const int localZ = iz - sp.zStart;
            const std::size_t sliceN = static_cast<std::size_t>(nx_) * ny_;
            out.pixels.resize(sliceN);
            std::memcpy(out.pixels.data(),
                        sp.volume.data() + static_cast<std::size_t>(localZ) * sliceN,
                        sliceN * sizeof(float));
            const bool corPending =
                (progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
                 progress_.corRecord.status == CorSolveStatus::FailedLowConfidence);
            out.ok = true;
            out.isProvisional = corPending || pendingWork_.requiresFullRecompute || hasUnverifiedPoses_ || !header_.stationCalibrated;
            out.isFinalOfficial = (loadState() == SessionRunState::Completed && !out.isProvisional);
            out.statusNote = out.isFinalOfficial
                                 ? QStringLiteral("Official helical slice (%1)")
                                       .arg(corCenterSourceToString(out.corCenterSource))
                                 : QStringLiteral("Provisional helical slab #%1 (views %2..%3+1, source=%4)")
                                       .arg(sp.slabIndex)
                                       .arg(sp.reqViewLo1Based)
                                       .arg(sp.reqViewHi1Based)
                                       .arg(corCenterSourceToString(out.corCenterSource));
            return out;
        }
    }
    out.errorText = QStringLiteral("Slice z=%1 mm out of ROI").arg(zMm, 0, 'f', 2);
    return out;
}

IncrementalFinalizeResult HelicalIncrementalReconSession::finalizeAndVerify(const std::atomic<bool> *cancelFlag) {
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
                            ? QStringLiteral("Helical session is paused; resume before finalizing")
                            : (initState == SessionRunState::MemoryInsufficient)
                                  ? QStringLiteral("Cannot publish helical result: memory budget insufficient (%1)")
                                        .arg(progress_.corRecord.note)
                                  : QStringLiteral("Cannot publish helical result: missing calibrationScale.effectiveAirI0");
        return out;
    }
    if (initState == SessionRunState::Aborted || initState == SessionRunState::Conflict) {
        out.state = initState;
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = QStringLiteral("Cannot finalize helical session in state %1").arg(sessionRunStateToString(initState));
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

    // Ensure B-side Helical auto-COR is solved & locked before publishing official result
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
    if (loadState() == SessionRunState::MemoryInsufficient ||
        progress_.corRecord.status == CorSolveStatus::WaitingForCoverage ||
        progress_.corRecord.status == CorSolveStatus::FailedLowConfidence) {
        storeState((loadState() == SessionRunState::MemoryInsufficient) ? SessionRunState::MemoryInsufficient : SessionRunState::WaitingForCor);
        out.ok = true;
        out.publishable = false;
        out.state = loadState();
        out.progress = progress_;
        out.pendingWork = pendingWork_;
        out.errorText = progress_.corRecord.note;
        writeStateFile(out.errorText);
        return out;
    }
    if (QString covErr; !evaluateOfficialPublishCoverage(header_, hParams_.uCorPx, roi_, &out.coverage, &covErr, source_.get(), hParams_.vCenterPx, hParams_.voxelSizeMm, options_.allowZeroRayUncoveredSlices)) {
        finalizeTerminalStateLocked(SessionRunState::Failed);
        out.ok = false; out.publishable = false; out.state = loadState(); out.progress = progress_; out.pendingWork = pendingWork_; out.errorText = covErr;
        writeStateFile(covErr); return out;
    }
    // Strict Stage-2 gate for full-scan Helical RAR: never publish until Stage-2 completes!
    const int alreadyCompleted = progress_.reusableOfficialSlabsCompleted;
    if (pendingWork_.requiresFullRecompute) {
        if (!options_.executeDeferredStage2InFinalize) {
            storeState(SessionRunState::PendingRecompute);
            out.ok = true;
            out.publishable = false;
            out.stage2Completed = false;
            out.state = loadState();
            out.progress = progress_;
            out.pendingWork = pendingWork_;
            out.errorText = QStringLiteral("Pending Stage-2 full-scan Helical RAR; preview only, not publishable");
            writeStateFile(out.errorText);
            return out;
        }
        QString s2Err;
        if (!computeStage2HelicalStripeCorrection(cancelFlag, &s2Err)) {
            finalizeTerminalStateLocked(SessionRunState::Failed);
            out.state = loadState();
            out.errorText = s2Err;
            return out;
        }
        progress_.completedSlabs = 0;
        for (auto &sp : slabs_) {
            sp.completed = false;
            if (!reconstructSlab(sp, cancelFlag, &s2Err)) {
                finalizeTerminalStateLocked(SessionRunState::Failed);
                out.state = loadState();
                out.errorText = s2Err;
                return out;
            }
            ++progress_.completedSlabs;
        }
        pendingWork_.requiresFullRecompute = false;
        pendingWork_.deferredArtifacts.clear();
        out.triggeredBackfillOrRecompute = true;
        out.stage2Completed = true;
        out.reusedIncrementalWork = false;
    } else {
        // Complete any slabs not yet finished mid-scan; reuse all already-completed slabs without recomputing!
        for (auto &sp : slabs_) {
            if (sp.completed) continue;
            if (pauseRequested_.load(std::memory_order_acquire)) {
                QString parkErr;
                const bool parked = parkAtSafeBoundary(
                    SessionExecutionPhase::HelicalSlab, ResumeGranularity::InPlaceSlabBoundary,
                    QStringLiteral("Helical finalize paused before slab #%1").arg(sp.slabIndex), &parkErr);
                out.ok = parked;
                out.publishable = false;
                out.state = loadState();
                out.progress = progress_;
                out.pendingWork = pendingWork_;
                if (!parked) out.errorText = parkErr;
                return out;
            }
            QString sErr;
            if (!reconstructSlab(sp, cancelFlag, &sErr)) {
                finalizeTerminalStateLocked(SessionRunState::Failed);
                out.state = loadState();
                out.errorText = sErr;
                return out;
            }
            ++progress_.completedSlabs;
            out.triggeredBackfillOrRecompute = true;
        }
        out.reusedIncrementalWork = (alreadyCompleted > 0);
    }

    if (!options_.exportOpts.outputDir.trimmed().isEmpty()) {
        std::vector<SessionExportSliceRef> exportRefs;
        exportRefs.reserve(slabs_.size());
        for (const auto &sp : slabs_) {
            exportRefs.push_back({sp.zStart, sp.zCount, &sp.volume});
        }
        setCurrentPhase(SessionExecutionPhase::FinalExport, false);
        QString expErr;
        const auto expOutcome = exportAndVerifySessionSlices(
            options_.exportOpts.outputDir, options_.exportOpts, nx_, ny_, totalNz_, hParams_.voxelSizeMm,
            exportRefs, &exportedSliceCount_, &exportFloatMin_, &exportFloatMax_, &pauseRequested_,
            [&](int exportedSoFar, QString *pErr) {
                return parkAtSafeBoundary(
                    SessionExecutionPhase::FinalExport, ResumeGranularity::InPlaceSlabBoundary,
                    QStringLiteral("Helical paused during final TIFF export after %1/%2 slices").arg(exportedSoFar).arg(totalNz_),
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
        meta.insert(QStringLiteral("szOriginMm"), header_.helical.szOriginMm);
        meta.insert(QStringLiteral("dzOriginMm"), header_.helical.dzOriginMm);
        meta.insert(QStringLiteral("initialDzMinusSzMm"), header_.helical.initialDzMinusSzMm());
        meta.insert(QStringLiteral("reusedIncrementalSlabs"), alreadyCompleted);
        meta.insert(QStringLiteral("stage2Completed"), out.stage2Completed);
        meta.insert(QStringLiteral("corInitMode"), corInitModeToString(header_.detector.corInitMode));
        meta.insert(QStringLiteral("centerPolicy"), reconCenterPolicyToString(options_.centerPolicy));
        meta.insert(QStringLiteral("corStatus"), corSolveStatusToString(progress_.corRecord.status));
        meta.insert(QStringLiteral("corCenterSource"), corCenterSourceToString(progress_.corRecord.centerSource));
        meta.insert(QStringLiteral("vCenterPx"), hParams_.vCenterPx);
        meta.insert(QStringLiteral("solvedCorResidualPx"), progress_.corRecord.solvedCorResidualPx);
        meta.insert(QStringLiteral("reusedProvisionalAccumulation"), progress_.corRecord.reusedProvisionalAccumulation);
        meta.insert(QStringLiteral("replayTriggered"), progress_.corRecord.replayTriggered);
        meta.insert(QStringLiteral("corConfidence"), progress_.corRecord.confidence);
        meta.insert(QStringLiteral("uCorPx"), hParams_.uCorPx);
        meta.insert(QStringLiteral("effectiveUCorPx"), hParams_.uCorPx);
        meta.insert(QStringLiteral("effectiveVCenterPx"), hParams_.vCenterPx);
        meta.insert(QStringLiteral("voxelWidthMm"), hParams_.voxelSizeMm); meta.insert(QStringLiteral("voxelHeightMm"), hParams_.voxelSizeMm);
        meta.insert(QStringLiteral("sliceWidth"), nx_); meta.insert(QStringLiteral("sliceHeight"), ny_);
        meta.insert(QStringLiteral("bitDepth"), options_.exportOpts.bitDepth == OutputBitDepth::Float32 ? 32 : 16);
        meta.insert(QStringLiteral("quantizationFloatMin"), static_cast<double>(fMin)); meta.insert(QStringLiteral("quantizationFloatMax"), static_cast<double>(fMax));
        meta.insert(QStringLiteral("publishable"), true);
        meta.insert(QStringLiteral("exportedSlices"), written);
        appendCoverageMetadataJson(&meta, out.coverage);
        QSaveFile mf(metaPath);
        if (mf.open(QIODevice::WriteOnly)) {
            mf.write(QJsonDocument(meta).toJson(QJsonDocument::Indented));
            mf.commit();
            out.metadataJsonPath = metaPath;
        }
    }

    finalizeTerminalStateLocked(SessionRunState::Completed);
    clearSessionCheckpoint(pauseStatus_.taskCheckpointDir);
    writeStateFile(QStringLiteral("Helical session finalized and verified publishable"));
    out.ok = true;
    out.publishable = true;
    out.confirmedHistoricalCor = makeVerifiedHistoricalCorRecord(header_, progress_.corRecord, true);
    out.state = loadState();
    out.progress = progress_;
    out.pendingWork = pendingWork_;
    return out;
}

} // namespace ct::recon
