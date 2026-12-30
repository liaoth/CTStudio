#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/LeapCpuConeBeam.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconCoordTransform.h"
#include "processing/recon/ReconPhase2Helpers.h"

#include <algorithm>
#include <cmath>
#include <cstring>

// Include LEAP headers AFTER Qt/STL headers so LEAP macros never collide with Qt templates.
#include "tomographic_models.h"

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

int localMapFilterKernelToRampId(FdkFilterKernel kernel) {
    switch (kernel) {
    case FdkFilterKernel::SheppLogan: return 2;
    case FdkFilterKernel::Cosine: return 1;
    case FdkFilterKernel::RamLak:
    case FdkFilterKernel::Hamming:
    case FdkFilterKernel::Hann:
    default: return -1;
    }
}

int localMapProjectorModel(ProjectorModel model) {
    return (model == ProjectorModel::VoxelDriven) ? parameters::VOXEL_DRIVEN : parameters::SEPARABLE_FOOTPRINT;
}

void computeSlabDetectorRowRange(const ReconGeometry &geom,
                                 const ReconRoiBox &roi,
                                 double slabZMinMm,
                                 double slabZMaxMm,
                                 int *outRowStart,
                                 int *outRowEnd) {
    const double maxAbsX = std::max(std::abs(roi.xMinMm), std::abs(roi.xMaxMm));
    const double maxAbsY = std::max(std::abs(roi.yMinMm), std::abs(roi.yMaxMm));
    const double fovR = std::hypot(maxAbsX, maxAbsY);
    const double minDen = std::max(1.0, geom.sodMm - fovR);
    const double magMax = geom.sddMm / minDen;
    const double zLo = std::min(slabZMinMm, slabZMaxMm);
    const double zHi = std::max(slabZMinMm, slabZMaxMm);
    const double vLoMm = std::min(zLo * magMax, zLo * (geom.sddMm / (geom.sodMm + fovR)));
    const double vHiMm = std::max(zHi * magMax, zHi * (geom.sddMm / (geom.sodMm + fovR)));
    const double rA = geom.vCenterPx + vLoMm / std::max(1e-6, geom.pixelHeightMm);
    const double rB = geom.vCenterPx + vHiMm / std::max(1e-6, geom.pixelHeightMm);
    const int margin = 8;
    const int r0 = std::clamp(static_cast<int>(std::floor(std::min(rA, rB))) - margin, 0, geom.detRows - 1);
    const int r1 = std::clamp(static_cast<int>(std::ceil(std::max(rA, rB))) + margin, r0, geom.detRows - 1);
    *outRowStart = r0;
    *outRowEnd = r1;
}

double computeParkerWeight(double betaRad,
                           double betaMaxRad,
                           double alphaRad,
                           double alphaMaxRad) {
    if (betaMaxRad < kPi + 2.0 * alphaMaxRad - 1e-6) return 1.0;
    const double delta = std::max(1e-6, 0.5 * (betaMaxRad - kPi));
    auto sin2Ramp = [](double t) {
        const double u = std::clamp(t, 0.0, 1.0);
        const double s = std::sin(0.5 * kPi * u);
        return s * s;
    };
    const double b1 = 2.0 * (delta - alphaRad);
    const double b2 = kPi - 2.0 * alphaRad;
    if (betaRad >= 0.0 && betaRad < b1) return sin2Ramp(betaRad / std::max(1e-6, b1));
    if (betaRad >= b1 && betaRad < b2) return 1.0;
    if (betaRad >= b2 && betaRad <= betaMaxRad) return sin2Ramp((betaMaxRad - betaRad) / std::max(1e-6, betaMaxRad - b2));
    return 0.0;
}

} // namespace

bool LeapIncrementalReconSession::normalizeRawProjection(const std::vector<float> &raw,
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
        // Dark+flat already applied on acquisition/detector; scale counts by explicit effectiveAirI0
        // without repeating dark/flat subtraction or guessing I0 from UInt16 range.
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

    // Online-equivalent Single-Material polynomial BHC (strictly pointwise: p' = c0*p + c1*p^2 + c2*p^3)
    if (options_.artifacts.bhc.enabled &&
        (options_.artifacts.bhc.method == BeamHardeningMethod::SingleMaterialPoly ||
         options_.artifacts.bhc.method == BeamHardeningMethod::LeapBHC)) {
        double effCoeffs[3] = {1.0, 0.0, 0.0};
        resolveEffectiveBhcPolyCoeffs(options_.artifacts.bhc, effCoeffs);
        for (std::size_t i = 0; i < n; ++i) {
            const double p = static_cast<double>((*outAtt)[i]);
            (*outAtt)[i] = static_cast<float>(effCoeffs[0] * p + effCoeffs[1] * p * p + effCoeffs[2] * p * p * p);
        }
    }
    return true;
}

double LeapIncrementalReconSession::computeViewAngularWeightRad(int idx1Based,
                                                                bool hasRightNeighbor,
                                                                double leftDeg,
                                                                double curDeg,
                                                                double rightDeg) const {
    const int nPlanned = std::max(1, header_.plannedProjectionCount);
    double dPhiDeg = plannedStepDeg_;
    if (nPlanned == 1) {
        dPhiDeg = std::abs(header_.plannedAngularSpanDeg);
    } else if (idx1Based == 1) {
        const double step = hasRightNeighbor ? std::abs(rightDeg - curDeg) : plannedStepDeg_;
        dPhiDeg = closed360Seam_ ? (0.5 * step) : step;
    } else if (idx1Based == nPlanned) {
        const double step = std::abs(curDeg - leftDeg);
        dPhiDeg = closed360Seam_ ? (0.5 * step) : step;
    } else {
        const double dL = std::abs(curDeg - leftDeg);
        const double dR = hasRightNeighbor ? std::abs(rightDeg - curDeg) : dL;
        dPhiDeg = 0.5 * (dL + dR);
    }

    const double spanAbs = std::abs(header_.plannedAngularSpanDeg);
    double redundancy = 1.0;
    if (spanAbs >= 359.5) {
        const double effSpan = closed360Seam_ ? 360.0 : spanAbs;
        double coverage = 1.0;
        if (effSpan > 360.5) {
            const double dirSign =
                (header_.plannedAngularSpanDeg < 0.0 || header_.rotationDir == RotationDirection::CounterClockwise) ? -1.0 : 1.0;
            const double phiRel = std::max(0.0, dirSign * (curDeg - alignedStartAngleDeg_));
            const double rem = std::fmod(phiRel, 360.0);
            int count = 0;
            for (double a = rem; a <= effSpan + 1e-3; a += 360.0) {
                if (a >= -1e-3) ++count;
            }
            coverage = static_cast<double>(std::max(1, count));
        }
        redundancy = 0.5 / coverage;
    }
    return (dPhiDeg * kPi / 180.0) * redundancy;
}

bool LeapIncrementalReconSession::accumulateViewBatchIntoSlabs(int firstIdx1Based,
                                                               int lastIdx1Based,
                                                               bool flushFinalEndpoint,
                                                               const std::vector<int> &targetSlabIndices,
                                                               const std::atomic<bool> *cancelFlag,
                                                               QString *error) {
    if (firstIdx1Based > lastIdx1Based || targetSlabIndices.empty()) return true;
    const int batchCount = lastIdx1Based - firstIdx1Based + 1;
    const int nPlanned = header_.plannedProjectionCount;

    std::vector<CommittedProjectionRecord> recs(static_cast<std::size_t>(batchCount));
    std::vector<double> viewWeightRad(static_cast<std::size_t>(batchCount), 0.0);
    std::vector<float> batchPhis(static_cast<std::size_t>(batchCount), 0.0f);

    double prevAngleDeg = header_.plannedStartAngleDeg;
    if (firstIdx1Based > 1) {
        CommittedProjectionRecord prevRec;
        if (!source_->readProjectionRecord(firstIdx1Based - 1, &prevRec, error)) return false;
        prevAngleDeg = prevRec.cumulativeAngleDeg;
    }
    double trailingRightDeg = 0.0;
    bool hasTrailingRight = false;
    if (lastIdx1Based < nPlanned) {
        CommittedProjectionRecord nextRec;
        if (source_->readProjectionRecord(lastIdx1Based + 1, &nextRec, nullptr)) {
            trailingRightDeg = nextRec.cumulativeAngleDeg;
            hasTrailingRight = true;
        }
    }

    for (int i = 0; i < batchCount; ++i) {
        if (!source_->readProjectionRecord(firstIdx1Based + i, &recs[static_cast<std::size_t>(i)], error)) {
            return false;
        }
        batchPhis[static_cast<std::size_t>(i)] = static_cast<float>(recs[static_cast<std::size_t>(i)].cumulativeAngleDeg);
    }

    // Always derive turn-aligned start angle & closed-360 seam from verified committed views #1 and #2
    // so resumed batches (firstIdx1Based > 1) compute identical endpoint & Parker weights as fresh runs.
    CommittedProjectionRecord firstCommittedRec;
    if (firstIdx1Based == 1) {
        firstCommittedRec = recs[0];
        alignedStartAngleDeg_ =
            alignStartAngleToFirstMeasuredTurnDeg(header_.plannedStartAngleDeg, firstCommittedRec.cumulativeAngleDeg);
    } else if (source_->readProjectionRecord(1, &firstCommittedRec, nullptr)) {
        alignedStartAngleDeg_ =
            alignStartAngleToFirstMeasuredTurnDeg(header_.plannedStartAngleDeg, firstCommittedRec.cumulativeAngleDeg);
    }

    if (nPlanned >= 3 && std::abs(std::abs(header_.plannedAngularSpanDeg) - 360.0) <= 0.5 &&
        !(header_.projsPerTurn > 0 && nPlanned == header_.projsPerTurn + 1)) {
        const ProjectionSourceWatermark wmNow = source_->watermark();
        const int avail = std::clamp(std::max(lastIdx1Based, wmNow.committedContiguousCount), 0, nPlanned);
        CommittedProjectionRecord rFirst, rLast;
        if (avail >= 2 &&
            source_->readProjectionRecord(1, &rFirst, nullptr) &&
            source_->readProjectionRecord(avail, &rLast, nullptr)) {
            if (firstIdx1Based == 1 || avail >= nPlanned) {
                closed360Seam_ = isClosed360SeamFromAngles(
                    nPlanned, header_.plannedAngularSpanDeg,
                    rFirst.cumulativeAngleDeg, rLast.cumulativeAngleDeg, avail);
                plannedStepDeg_ = closed360Seam_ ? (360.0 / static_cast<double>(nPlanned - 1))
                                                 : (360.0 / static_cast<double>(nPlanned));
            } else if (firstIdx1Based >= 3) {
                CommittedProjectionRecord rPref;
                if (source_->readProjectionRecord(firstIdx1Based - 1, &rPref, nullptr)) {
                    closed360Seam_ = isClosed360SeamFromAngles(
                        nPlanned, header_.plannedAngularSpanDeg,
                        rFirst.cumulativeAngleDeg, rPref.cumulativeAngleDeg, firstIdx1Based - 1);
                    plannedStepDeg_ = closed360Seam_ ? (360.0 / static_cast<double>(nPlanned - 1))
                                                     : (360.0 / static_cast<double>(nPlanned));
                }
            }
        }
    }

    // Record exact seam weight provenance baked into view #1 (never overwritten by subsequent batches).
    if (firstIdx1Based == 1) {
        view1AccumulatedClosedSeam_ = closed360Seam_ ? 1 : 0;
    }

    for (int i = 0; i < batchCount; ++i) {
        const int idx1 = firstIdx1Based + i;
        const double leftDeg = (i == 0) ? prevAngleDeg : recs[static_cast<std::size_t>(i - 1)].cumulativeAngleDeg;
        const double curDeg = recs[static_cast<std::size_t>(i)].cumulativeAngleDeg;
        bool hasR = false;
        double rightDeg = curDeg;
        if (i + 1 < batchCount) {
            rightDeg = recs[static_cast<std::size_t>(i + 1)].cumulativeAngleDeg;
            hasR = true;
        } else if (hasTrailingRight) {
            rightDeg = trailingRightDeg;
            hasR = true;
        } else if (flushFinalEndpoint && idx1 == nPlanned) {
            hasR = false;
        }
        viewWeightRad[static_cast<std::size_t>(i)] =
            computeViewAngularWeightRad(idx1, hasR, leftDeg, curDeg, rightDeg);
    }

    const int detRows = geom_.detRows;
    const int detCols = geom_.detCols;
    std::vector<std::vector<float>> attViews(static_cast<std::size_t>(batchCount));
    std::vector<float> rawBuf;
    for (int i = 0; i < batchCount; ++i) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Incremental batch cancelled");
            return false;
        }
        if (!source_->loadProjectionPixels(firstIdx1Based + i, &rawBuf, error)) return false;
        if (!normalizeRawProjection(rawBuf, recs[static_cast<std::size_t>(i)].appliedCorrections,
                                    &attViews[static_cast<std::size_t>(i)])) {
            if (error) *error = QStringLiteral("Failed normalizing projection #%1").arg(firstIdx1Based + i);
            return false;
        }
    }

    const double tauMm = geom_.txOffset.effectiveTauMm();
    const double spanAbs = std::abs(header_.plannedAngularSpanDeg);
    const bool applyParker = !geom_.offsetScan &&
                             ((geom_.shortScanMode == ShortScanMode::ForceOn) ||
                              (geom_.shortScanMode == ShortScanMode::Auto && spanAbs < 359.5 && spanAbs >= 180.0));
    const double betaMaxRad = spanAbs * kPi / 180.0;
    const double gammaRad = std::asin(std::clamp(tauMm / std::hypot(geom_.sodMm, tauMm), -0.99, 0.99));
    const double uMin = (0.0 - geom_.uCorPx) * geom_.pixelWidthMm / geom_.sddMm;
    const double uMax = (static_cast<double>(detCols - 1) - geom_.uCorPx) * geom_.pixelWidthMm / geom_.sddMm;
    const double alphaMaxRad = std::min(std::abs(std::atan(uMin) - gammaRad), std::abs(std::atan(uMax) - gammaRad));
    const double dirSign = (header_.plannedAngularSpanDeg < 0.0 || header_.rotationDir == RotationDirection::CounterClockwise) ? -1.0 : 1.0;

    const double offsetX = 0.5 * (roi_.xMinMm + roi_.xMaxMm);
    const double offsetY = 0.5 * (roi_.yMinMm + roi_.yMaxMm);
    const double magFactor = geom_.sodMm / geom_.sddMm;
    const float fbpScalarPerRad = static_cast<float>(
        (1.0 / (2.0 * kPi)) *
        (geom_.pixelWidthMm * magFactor) * (geom_.pixelHeightMm * magFactor) /
        (geom_.voxelWidthMm * geom_.voxelWidthMm * geom_.voxelHeightMm));

    tomographicModels tm;
    std::vector<float> slabProj;
    std::vector<float> paddedProj;
    std::vector<float> fBatch;

    for (const int slabIdx : targetSlabIndices) {
        if (cancelFlag && cancelFlag->load(std::memory_order_relaxed)) {
            if (error) *error = QStringLiteral("Incremental batch cancelled");
            return false;
        }
        SlabPlan &sp = slabs_[static_cast<std::size_t>(slabIdx)];
        if (sp.accumVolume.size() != static_cast<std::size_t>(sp.zCount) * ny_ * nx_) {
            sp.accumVolume.assign(static_cast<std::size_t>(sp.zCount) * ny_ * nx_, 0.0f);
        }

        const double slabZMin = roi_.zMinMm + static_cast<double>(sp.zStart) * geom_.voxelHeightMm;
        const double slabZMax = roi_.zMinMm + static_cast<double>(sp.zStart + sp.zCount) * geom_.voxelHeightMm;
        const double offsetZ = 0.5 * (slabZMin + slabZMax);

        int r0 = 0, r1 = detRows - 1;
        computeSlabDetectorRowRange(geom_, roi_, slabZMin, slabZMax, &r0, &r1);
        const int subRows = r1 - r0 + 1;
        const double subCenterRow = geom_.vCenterPx - static_cast<double>(r0);

        slabProj.resize(static_cast<std::size_t>(batchCount) * subRows * detCols);
        for (int vi = 0; vi < batchCount; ++vi) {
            const float *src = attViews[static_cast<std::size_t>(vi)].data();
            float *dst = slabProj.data() + static_cast<std::size_t>(vi) * subRows * detCols;
            std::memcpy(dst, src + static_cast<std::size_t>(r0) * detCols,
                        static_cast<std::size_t>(subRows) * detCols * sizeof(float));
        }

        float *activeProj = slabProj.data();
        int activeCols = detCols;
        double activeCenterCol = geom_.uCorPx;
        if (geom_.offsetScan && spanAbs >= 359.0) {
            if (prepareOffsetScanPaddedSlab(slabProj.data(), batchCount, subRows, detCols, geom_,
                                            &paddedProj, &activeCols, &activeCenterCol)) {
                activeProj = paddedProj.data();
            }
        }

        std::vector<float> invCone(static_cast<std::size_t>(subRows) * activeCols);
        std::vector<float> preWeight(static_cast<std::size_t>(subRows) * activeCols);
        for (int iv = 0; iv < subRows; ++iv) {
            const double v = (static_cast<double>(iv) - subCenterRow) * geom_.pixelHeightMm / geom_.sddMm;
            for (int iu = 0; iu < activeCols; ++iu) {
                const double u = (static_cast<double>(iu) - activeCenterCol) * geom_.pixelWidthMm / geom_.sddMm;
                const double invC = 1.0 / std::sqrt(1.0 + u * u + v * v);
                const std::size_t idx = static_cast<std::size_t>(iv) * activeCols + iu;
                invCone[idx] = static_cast<float>(invC);
                preWeight[idx] = static_cast<float>(invC * (1.0 + (tauMm / geom_.sodMm) * u));
            }
        }

        for (int vi = 0; vi < batchCount; ++vi) {
            const double wAng = viewWeightRad[static_cast<std::size_t>(vi)];
            const double betaDeg = std::max(0.0, dirSign * (recs[static_cast<std::size_t>(vi)].cumulativeAngleDeg - alignedStartAngleDeg_));
            const double betaRad = betaDeg * kPi / 180.0;
            float *vPtr = activeProj + static_cast<std::size_t>(vi) * subRows * activeCols;
            for (int iv = 0; iv < subRows; ++iv) {
                for (int iu = 0; iu < activeCols; ++iu) {
                    const std::size_t pIdx = static_cast<std::size_t>(iv) * activeCols + iu;
                    double w = static_cast<double>(preWeight[pIdx]) * wAng;
                    if (applyParker) {
                        const double u = (static_cast<double>(iu) - activeCenterCol) * geom_.pixelWidthMm / geom_.sddMm;
                        const double alphaRad = dirSign * std::atan(u) - gammaRad;
                        w *= computeParkerWeight(betaRad, betaMaxRad, alphaRad, alphaMaxRad);
                    }
                    vPtr[pIdx] *= static_cast<float>(w);
                }
            }
        }

        tm.reset();
        tm.set_log_error();
        if (!tm.set_conebeam(batchCount,
                             subRows,
                             activeCols,
                             static_cast<float>(geom_.pixelHeightMm),
                             static_cast<float>(geom_.pixelWidthMm),
                             static_cast<float>(subCenterRow),
                             static_cast<float>(activeCenterCol),
                             batchPhis.data(),
                             static_cast<float>(geom_.sodMm),
                             static_cast<float>(geom_.sddMm),
                             static_cast<float>(tauMm),
                             static_cast<float>(geom_.detectorTiltDeg),
                             0.0f,
                             0.0f)) {
            if (error) *error = QStringLiteral("LEAP set_conebeam failed in incremental batch");
            return false;
        }
        tm.params.axisOfSymmetry = 1.0e6f;
        tm.set_flatDetector();
        tm.set_volumeDimensionOrder(parameters::ZYX);
        if (!tm.set_volume(nx_, ny_, sp.zCount,
                           static_cast<float>(geom_.voxelWidthMm),
                           static_cast<float>(geom_.voxelHeightMm),
                           static_cast<float>(offsetX),
                           static_cast<float>(offsetY),
                           static_cast<float>(offsetZ))) {
            if (error) *error = QStringLiteral("LEAP set_volume failed in incremental batch");
            return false;
        }
        tm.set_projector(localMapProjectorModel(geom_.projectorModel));
        tm.set_rampID(localMapFilterKernelToRampId(geom_.filterKernel));
        tm.params.set_offsetScan(false);
        tm.set_GPU(useGpu_ ? gpuId_ : -1);

        if (!tm.rampFilterProjections(activeProj, /*data_on_cpu=*/true, fbpScalarPerRad)) {
            if (error) *error = QStringLiteral("LEAP rampFilterProjections failed in incremental batch");
            return false;
        }
        for (int vi = 0; vi < batchCount; ++vi) {
            float *vPtr = activeProj + static_cast<std::size_t>(vi) * subRows * activeCols;
            for (std::size_t p = 0; p < invCone.size(); ++p) {
                vPtr[p] *= invCone[p];
            }
        }

        fBatch.assign(static_cast<std::size_t>(sp.zCount) * ny_ * nx_, 0.0f);
        const bool bpOk = useGpu_
                              ? tm.weightedBackproject(activeProj, fBatch.data(), /*doDBP=*/false, /*data_on_cpu=*/true)
                              : detail::cpuBackprojectFilteredConeBeam(tm.params, activeProj, fBatch.data());
        if (!bpOk) {
            if (error) *error = QStringLiteral("LEAP weightedBackproject failed in incremental batch");
            return false;
        }
        for (std::size_t k = 0; k < fBatch.size(); ++k) {
            sp.accumVolume[k] += fBatch[k];
        }
    }
    return true;
}

} // namespace ct::recon
