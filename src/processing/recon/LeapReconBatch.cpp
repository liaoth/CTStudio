#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/LeapPhase2Solvers.h"
#include "processing/recon/LeapReconInternal.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconNonV1PublishInternal.h"
#include "processing/recon/ReconScheduler.h"
#include "processing/recon/ReconSessionExportBridge.h"

#include <QDir>
#include <QFileInfo>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <future>
#include <memory>
#include <mutex>
#include <new>
#include <thread>
#include <vector>

// Include LEAP headers AFTER Qt/STL headers so LEAP math macros cannot collide with Qt templates.
#include "tomographic_models.h"

namespace ct::recon {
namespace {

std::mutex &leapProjLoopHookMutex() {
    static std::mutex m;
    return m;
}

std::function<void(int, int, bool)> &leapProjLoopHookStorage() {
    static std::function<void(int, int, bool)> fn;
    return fn;
}

void invokeLeapProjLoopHookIfSet(int slabIdx, int viewIdx, bool beforeStreamNext) {
    std::function<void(int, int, bool)> fn;
    {
        std::lock_guard<std::mutex> lk(leapProjLoopHookMutex());
        fn = leapProjLoopHookStorage();
    }
    if (fn) fn(slabIdx, viewIdx, beforeStreamNext);
}

std::vector<double> buildMultiZProbePositions(const ReconRoiBox &roi, double voxH, int totalNz) {
    const double zLo = roi.zMinMm + 0.5 * voxH;
    const double zHi = std::max(zLo, roi.zMaxMm - 0.5 * voxH);
    if (totalNz <= 1 || zHi <= zLo + 1e-6) {
        return {roi.centerZMm()};
    }
    std::vector<double> fracs;
    if (totalNz <= 4) {
        fracs = {0.15, 0.50, 0.85};
    } else {
        fracs = {0.10, 0.30, 0.50, 0.70, 0.90};
    }
    std::vector<double> zs;
    zs.reserve(fracs.size());
    for (double f : fracs) {
        const double z = std::clamp(roi.zMinMm + f * (roi.zMaxMm - roi.zMinMm), zLo, zHi);
        if (zs.empty() || std::abs(z - zs.back()) > 0.25 * voxH) {
            zs.push_back(z);
        }
    }
    return zs.empty() ? std::vector<double>{roi.centerZMm()} : zs;
}

bool estimateCbctMultiZAutoWindow(const ReconDatasetInfo &info,
                                  const ReconGeometry &geom,
                                  const ReconRoiBox &roi,
                                  const std::vector<float> &darkField,
                                  const std::vector<float> &airField,
                                  const HardwareCaps &caps,
                                  const HardwareSchedule &sched,
                                  HardwareProfile profile,
                                  bool useGpu,
                                  int gpuId,
                                  int nx,
                                  int ny,
                                  int totalNz,
                                  const std::atomic<bool> *cancelFlag,
                                  const ProgressCallback &progressCb,
                                  const std::vector<helical::CommittedSliceRecord> *expectedFrameRecords,
                                  float *outFMin,
                                  float *outFMax,
                                  QString *error) {
    const std::vector<double> probeZs = buildMultiZProbePositions(roi, geom.voxelHeightMm, totalNz);
    const int fullNumAngles = std::min(geom.totalFrames, static_cast<int>(info.framePaths.size()));
    const std::vector<double> fullAngles = geom.effectiveAnglesDeg();

    // Uniformly subsample views to ~240 for fast low-RAM multi-Z window probing while preserving
    // exact FDK attenuation scale, angular span, Parker short-scan, and Half-Fan weighting.
    constexpr int kTargetProbeViews = 240;
    std::vector<int> probeViewIndices;
    ReconGeometry probeGeom = geom;
    if (fullNumAngles > kTargetProbeViews && fullAngles.size() >= static_cast<std::size_t>(fullNumAngles)) {
        probeViewIndices.reserve(kTargetProbeViews);
        probeGeom.anglesDeg.clear();
        probeGeom.anglesDeg.reserve(kTargetProbeViews);
        for (int k = 0; k < kTargetProbeViews; ++k) {
            const int idx = static_cast<int>(
                std::llround(static_cast<double>(k) * static_cast<double>(fullNumAngles - 1) /
                             static_cast<double>(kTargetProbeViews - 1)));
            if (probeViewIndices.empty() || idx != probeViewIndices.back()) {
                probeViewIndices.push_back(idx);
                probeGeom.anglesDeg.push_back(fullAngles[static_cast<std::size_t>(idx)]);
            }
        }
        probeGeom.totalFrames = static_cast<int>(probeViewIndices.size());
    } else {
        probeViewIndices.resize(static_cast<std::size_t>(fullNumAngles));
        for (int i = 0; i < fullNumAngles; ++i) probeViewIndices[static_cast<std::size_t>(i)] = i;
        probeGeom.totalFrames = fullNumAngles;
        if (static_cast<int>(probeGeom.anglesDeg.size()) > fullNumAngles) {
            probeGeom.anglesDeg.resize(static_cast<std::size_t>(fullNumAngles));
        }
    }

    const int probeAngles = static_cast<int>(probeViewIndices.size());
    struct ProbeBand {
        double zMm = 0.0;
        int rowLo = 0;
        int rowHi = 0;
        int subRows = 1;
        double subCenterRow = 0.0;
        std::uint64_t bytes = 0;
    };
    std::vector<ProbeBand> bands;
    bands.reserve(probeZs.size());
    for (double zMm : probeZs) {
        int rowsNeeded[2] = {0, std::max(0, probeGeom.detRows - 1)};
        if (probeGeom.modality != ReconModality::Laminography &&
            !(probeGeom.modality == ReconModality::FanBeam && probeGeom.fanInputLayout == FanInputLayout::SingleSinogram2D)) {
            tomographicModels probeTm;
            if (!detail::configureLeapUnifiedGeometry(probeTm, probeGeom, probeGeom.detRows, probeGeom.vCenterPx, 0,
                                                      nx, ny, 1, probeGeom.voxelWidthMm, probeGeom.voxelHeightMm,
                                                      roi.centerXMm(), roi.centerYMm(), zMm,
                                                      useGpu, gpuId, error)) {
                return false;
            }
            probeTm.params.set_offsetScan(probeGeom.offsetScan);
            if (probeTm.params.rowRangeNeededForBackprojection(0, 0, rowsNeeded)) {
                rowsNeeded[0] = std::clamp(rowsNeeded[0] - 4, 0, probeGeom.detRows - 1);
                rowsNeeded[1] = std::clamp(rowsNeeded[1] + 4, rowsNeeded[0], probeGeom.detRows - 1);
            }
        }
        ProbeBand b;
        b.zMm = zMm;
        b.rowLo = rowsNeeded[0];
        b.rowHi = rowsNeeded[1];
        b.subRows = b.rowHi - b.rowLo + 1;
        b.subCenterRow = probeGeom.vCenterPx - static_cast<double>(b.rowLo);
        b.bytes = static_cast<std::uint64_t>(probeAngles) * static_cast<std::uint64_t>(b.subRows) *
                  static_cast<std::uint64_t>(probeGeom.detCols) * sizeof(float);
        bands.push_back(b);
    }

    // Group probe bands into memory-safe passes (single disk pass on normal workstations, chunked on low-RAM hosts).
    const std::uint64_t availRam = caps.freeRamBytes > 0 ? caps.freeRamBytes : (4ULL << 30);
    const std::uint64_t passBudget = std::min<std::uint64_t>(
        4ULL << 30, std::max<std::uint64_t>(256ULL << 20, availRam / 6));

    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
    const int winSize = std::max(2, sched.prefetchQueueDepth);
    const int readers = std::clamp(sched.ioReaderThreads, 1, winSize);

    std::vector<detail::SliceWindowStats> statsList;
    statsList.reserve(bands.size());
    std::vector<float> sliceBuf(static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny), 0.0f);

    std::size_t bi = 0;
    while (bi < bands.size()) {
        std::size_t bj = bi;
        std::uint64_t accBytes = 0;
        while (bj < bands.size()) {
            if (bj > bi && accBytes + bands[bj].bytes > passBudget) break;
            accBytes += bands[bj].bytes;
            ++bj;
        }
        const std::size_t batchCount = bj - bi;
        std::vector<std::vector<float>> slabBufs(batchCount);
        for (std::size_t k = 0; k < batchCount; ++k) {
            const auto &b = bands[bi + k];
            slabBufs[k].assign(static_cast<std::size_t>(probeAngles) * static_cast<std::size_t>(b.subRows) *
                                   static_cast<std::size_t>(probeGeom.detCols),
                               0.0f);
        }

        if (progressCb) {
            ReconProgress pr;
            pr.totalSlices = totalNz;
            pr.stageText = QStringLiteral("Auto-estimating 16-bit window (%1 Z probes)...")
                               .arg(static_cast<int>(bands.size()));
            progressCb(pr);
        }

        helical::ParallelProjectionStream stream(
            info.toHelicalScanInfo(), geom.toHelicalParams(), probeViewIndices,
            /*binFactor=*/1, profile, /*populateCache=*/false,
            cancelFlag, /*forceExactFloat32Cache=*/true,
            sched.batchProjCacheBudgetBytes, readers, winSize, expectedFrameRecords);

        for (int vi = 0; vi < probeAngles; ++vi) {
            if (cancelFlag && cancelFlag->load()) {
                if (error) *error = QStringLiteral("Canceled");
                return false;
            }
            std::shared_ptr<const std::vector<float>> fp;
            QString ioErr;
            if (!stream.next(static_cast<std::size_t>(vi), &fp, &ioErr) || !fp) {
                if (error) *error = ioErr.isEmpty() ? QStringLiteral("Probe projection load failed") : ioErr;
                return false;
            }
            for (std::size_t k = 0; k < batchCount; ++k) {
                const auto &b = bands[bi + k];
                const std::size_t vStride =
                    static_cast<std::size_t>(b.subRows) * static_cast<std::size_t>(probeGeom.detCols);
                convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                                 probeGeom.detRows, probeGeom.detCols, b.rowLo, b.rowHi,
                                                 probeGeom.verticalFlip, probeGeom.darkFlat.perViewAirDriftNorm,
                                                 probeGeom.darkFlat.airBorderWidthPx,
                                                 slabBufs[k].data() + static_cast<std::size_t>(vi) * vStride);
            }
        }

        for (std::size_t k = 0; k < batchCount; ++k) {
            if (cancelFlag && cancelFlag->load()) {
                if (error) *error = QStringLiteral("Canceled");
                return false;
            }
            const auto &b = bands[bi + k];
            if (!applyRingRemovalToSlab(slabBufs[k].data(), probeAngles, b.subRows, probeGeom.detCols,
                                        probeGeom.artifacts.ring, error) ||
                !applyBeamHardeningToSlab(slabBufs[k].data(), probeAngles, b.subRows, probeGeom.detCols,
                                          probeGeom.artifacts.bhc, error)) {
                return false;
            }
            tomographicModels tm;
            if (!detail::configureLeapUnifiedGeometry(tm, probeGeom, b.subRows, b.subCenterRow, b.rowLo,
                                                      nx, ny, 1, probeGeom.voxelWidthMm, probeGeom.voxelHeightMm,
                                                      roi.centerXMm(), roi.centerYMm(), b.zMm,
                                                      useGpu, gpuId, error)) {
                return false;
            }
            std::fill(sliceBuf.begin(), sliceBuf.end(), 0.0f);
            if (!detail::executeLeapPhase2Reconstruction(tm, probeGeom, b.subRows, b.subCenterRow, b.rowLo,
                                                         nx, ny, 1, probeGeom.voxelWidthMm, probeGeom.voxelHeightMm,
                                                         roi.centerXMm(), roi.centerYMm(), b.zMm,
                                                         slabBufs[k].data(), sliceBuf.data(), useGpu, gpuId,
                                                         cancelFlag, error)) {
                return false;
            }
            statsList.push_back(detail::computeSliceWindowStats(sliceBuf));
            slabBufs[k].clear();
            slabBufs[k].shrink_to_fit();
        }
        bi = bj;
    }

    detail::computeAntiClipping16BitWindow(statsList, outFMin, outFMax);
    return true;
}

} // namespace

ReconBatchResult LeapReconBackend::reconstructVolumeBatch(
    const ReconDatasetInfo &info,
    const ReconGeometry &geom,
    const ReconRoiBox &roi,
    const std::vector<float> &darkField,
    const std::vector<float> &airField,
    const ReconExportOptions &exportOpts,
    HardwareProfile profile,
    const HardwareOverrides &overrides,
    const std::atomic<bool> *cancelFlag,
    const ProgressCallback &progressCb) const {
    ReconBatchResult out;
    out.outputDir = exportOpts.outputDir;
    const auto t0 = std::chrono::steady_clock::now();

    if (geom.modality == ReconModality::Helical) {
        out.errorText = QStringLiteral("Unavailable: LEAP backend supports CBCT, Fan-Beam, and Laminography.");
        return out;
    }
    if (!info.valid || info.framePaths.isEmpty()) {
        out.errorText = QStringLiteral("Invalid CT dataset");
        return out;
    }
    const bool isSinogram2D = (geom.modality == ReconModality::FanBeam &&
                               geom.fanInputLayout == FanInputLayout::SingleSinogram2D);
    if ((!isSinogram2D && !validateDarkFlatFields(geom, darkField, airField, &out.errorText)) ||
        !validateArtifactPipelineOptionsForModality(geom.modality, geom.artifacts, &out.errorText)) {
        return out;
    }
    if (!info.isSessionV1Archive &&
        !verifyDatasetIdentityOnDisk(info.directory, info.directory,
                                     {QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1}, &out.errorText)) {
        return out;
    }

    const HardwareCaps caps = probeUnifiedHardwareCaps();
    const ReconBackendKind reqBackend = forceCpu_ ? ReconBackendKind::LeapCpu : exportOpts.backend;
    const HardwareSchedule sched = computeUnifiedHardwareSchedule(
        caps, geom, roi, profile, overrides, exportOpts.bitDepth, reqBackend);
    if (sched.memoryInsufficient) {
        out.errorText = sched.memoryWarning;
        return out;
    }

    int gpuId = sched.useGpu && !sched.activeGpuIds.empty() ? sched.activeGpuIds.front() : -1;
    const bool useGpu = sched.useGpu && gpuId >= 0;
    const QString resolvedBackend = useGpu ? QStringLiteral("LEAP CUDA (GPU%1)").arg(gpuId)
                                           : QStringLiteral("LEAP CPU");
    out.backendUsed = resolvedBackend;

    ReconGeometry effGeom = geom;
    if (effGeom.modality == ReconModality::Laminography) {
        // LEAP non-axially-aligned modular beam enforces cubic voxels; keep Z grid consistent.
        effGeom.voxelHeightMm = effGeom.voxelWidthMm;
    }
    const int nx = roi.nx(effGeom.voxelWidthMm);
    const int ny = roi.ny(effGeom.voxelWidthMm);
    const int totalNz = roi.nz(effGeom.voxelHeightMm);
    out.totalSlices = totalNz;

    // Resume safety: verify compatibility BEFORE creating or touching recon_metadata.json!
    bool hasMatchingMeta = false;
    float savedMin = exportOpts.floatMin;
    float savedMax = exportOpts.floatMax;
    helical::OfflineSlabLedger ledger;
    QString verifiedContentDigest, verifiedJobSig;
    std::vector<helical::CommittedSliceRecord> expectedFrameRecords;
    if (exportOpts.skipExistingSlabs) {
        if (!verifyUnifiedResumeCompatibility(exportOpts.outputDir, info, geom, roi, darkField, airField,
                                              exportOpts, resolvedBackend, &hasMatchingMeta,
                                              &savedMin, &savedMax, &out.errorText,
                                              &ledger, &verifiedContentDigest, &verifiedJobSig,
                                              &expectedFrameRecords)) {
            return out;
        }
    }
    if (expectedFrameRecords.empty()) {
        bool allReadable = false;
        verifiedContentDigest = computeOrderedProjectionContentDigest(info, geom, &allReadable, &expectedFrameRecords);
        if (!allReadable || expectedFrameRecords.empty()) {
            out.errorText = QStringLiteral("Failed to read projection files for input verification");
            return out;
        }
    }

    if (!QDir().mkpath(exportOpts.outputDir)) {
        out.errorText = QStringLiteral("Failed to create output directory: %1").arg(exportOpts.outputDir);
        return out;
    }

    float fMin = exportOpts.floatMin;
    float fMax = exportOpts.floatMax;
    const bool hasCommittedMeta = hasMatchingMeta && !ledger.committedSlices.empty() && (savedMax > savedMin);
    const bool verifiedAutoMeta = hasCommittedMeta && ledger.autoWindowVerificationVersion >= helical::kVerifiedAutoWindowVersion;
    if (exportOpts.bitDepth == OutputBitDepth::UInt16) {
        if (hasCommittedMeta && (!exportOpts.autoEstimateWindow || verifiedAutoMeta)) {
            fMin = savedMin;
            fMax = savedMax;
        } else if (exportOpts.autoEstimateWindow) {
            float estMin = exportOpts.floatMin;
            float estMax = exportOpts.floatMax;
            if (isSinogram2D) {
                if (progressCb) {
                    ReconProgress pr;
                    pr.totalSlices = totalNz;
                    pr.stageText = QStringLiteral("Auto-estimating 16-bit window (2D sinogram)...");
                    progressCb(pr);
                }
                if (!helical::verifyFileMatchesRecord(info.framePaths.first(), expectedFrameRecords.front(), &out.errorText)) {
                    return out;
                }
                const ReconSliceResult probeSl = reconstructSingleSlice(
                    info, geom, roi, darkField, airField, roi.centerZMm(), profile, cancelFlag, nullptr);
                if (!probeSl.ok) {
                    if (cancelFlag && cancelFlag->load()) out.canceled = true;
                    out.errorText = probeSl.errorText;
                    return out;
                }
                if (!helical::verifyFileMatchesRecord(info.framePaths.first(), expectedFrameRecords.front(), &out.errorText)) {
                    return out;
                }
                detail::computeAntiClipping16BitWindow({detail::computeSliceWindowStats(probeSl.pixels)}, &estMin, &estMax);
            } else if (!estimateCbctMultiZAutoWindow(info, geom, roi, darkField, airField, caps, sched, profile,
                                              useGpu, gpuId, nx, ny, totalNz, cancelFlag, progressCb,
                                              &expectedFrameRecords, &estMin, &estMax, &out.errorText)) {
                if (cancelFlag && cancelFlag->load()) out.canceled = true;
                return out;
            }
            if (hasCommittedMeta) {
                if (!helical::windowsMatchWithinTolerance(savedMin, savedMax, estMin, estMax)) {
                    out.errorText = helical::formatLegacyAutoWindowMismatchError(savedMin, savedMax, estMin, estMax);
                    return out;
                }
                fMin = savedMin;
                fMax = savedMax;
            } else {
                fMin = estMin;
                fMax = estMax;
            }
            ledger.autoWindowVerificationVersion = helical::kVerifiedAutoWindowVersion;
        }
    }
    out.usedFloatMin = fMin;
    out.usedFloatMax = fMax;

    const QString metaPath = QDir(exportOpts.outputDir).filePath(QStringLiteral("recon_metadata.json"));
    const bool trackMetadata = exportOpts.writeMetadataJson || exportOpts.skipExistingSlabs;
    QJsonObject baseMetaRoot;
    if (trackMetadata) {
        baseMetaRoot = buildUnifiedReconMetadataObject(info, geom, roi, darkField, airField, exportOpts, sched,
                                                       resolvedBackend, fMin, fMax, totalNz,
                                                       verifiedContentDigest, verifiedJobSig);
        if (!hasMatchingMeta || !exportOpts.skipExistingSlabs || ledger.committedSlices.empty()) {
            ledger.runGeneration = helical::generateOfflineRunGeneration();
            ledger.autoWindowVerificationVersion =
                (exportOpts.bitDepth == OutputBitDepth::UInt16 && exportOpts.autoEstimateWindow)
                    ? helical::kVerifiedAutoWindowVersion
                    : 0;
            ledger.committedSlices.clear();
            QJsonObject initRoot = baseMetaRoot;
            helical::writeOfflineSlabLedgerToJson(&initRoot, ledger);
            if (!helical::writeMetadataJsonAtomic(metaPath, initRoot, &out.errorText)) return out;
        }
        out.metadataJsonPath = metaPath;
    } else if (!helical::invalidateStaleMetadataForOverwrite(exportOpts.outputDir, &out.errorText)) {
        return out;
    }

    const int numAngles = isSinogram2D
                              ? std::max(2, effGeom.totalFrames)
                              : std::min(effGeom.totalFrames, static_cast<int>(info.framePaths.size()));
    effGeom.totalFrames = numAngles;
    if (isSinogram2D) {
        effGeom.detRows = 1;
        effGeom.vCenterPx = 0.0;
    }
    if (static_cast<int>(effGeom.anglesDeg.size()) > numAngles) {
        effGeom.anglesDeg.resize(static_cast<std::size_t>(numAngles));
    }
    std::vector<int> allViews(static_cast<std::size_t>(numAngles));
    for (int i = 0; i < numAngles; ++i) allViews[static_cast<std::size_t>(i)] = i;

    const bool isClFullVolIter =
        (effGeom.modality == ReconModality::Laminography && effGeom.clAlgorithm == ClReconAlgorithm::OsSartTv);
    const int slabStep = isClFullVolIter ? totalNz : std::max(1, sched.slabNz);
    const int totalSlabs = (totalNz + slabStep - 1) / slabStep;
    const float *darkPtr = darkField.empty() ? nullptr : darkField.data();
    const QString outDirCopy = exportOpts.outputDir;
    const QString prefixCopy = exportOpts.filePrefix;
    const OutputBitDepth bitDepthCopy = exportOpts.bitDepth;
    const double voxWCopy = geom.voxelWidthMm;
    const int writerThreadsCopy = std::max(1, sched.tiffWriterThreads);

    std::vector<int> skippedIndices;
    std::vector<int> recomputedIndices;
    auto populateProof = [&]() {
        if (!trackMetadata) return;
        helical::populateExecutionProofFromLedger(&out.executionProof, info.directory, verifiedJobSig,
                                                  verifiedContentDigest, nx, ny, totalNz, bitDepthCopy,
                                                  ledger, skippedIndices, recomputedIndices);
    };
    struct SlabWriteResult {
        QString error;
        int slabNz = 0;
        std::vector<std::pair<int, helical::CommittedSliceRecord>> committed;
    };
    std::future<SlabWriteResult> pendingWrite;
    auto commitWrittenSlab = [&](const SlabWriteResult &wRes) -> bool {
        if (!wRes.error.isEmpty()) {
            out.errorText = wRes.error;
            return false;
        }
        if (trackMetadata &&
            !helical::commitSlabSlicesToMetadataFile(metaPath, baseMetaRoot, &ledger, wRes.committed, &out.errorText)) {
            return false;
        }
        for (const auto &kv : wRes.committed) recomputedIndices.push_back(kv.first);
        out.slicesWritten += wRes.slabNz;
        return true;
    };
    auto flushPendingWrite = [&]() -> bool {
        if (!pendingWrite.valid()) return true;
        return commitWrittenSlab(pendingWrite.get());
    };
    // Centralized cancel finalizer: ensures any in-flight async slab write and metadata ledger commit
    // finish cleanly before generating the authoritative in-memory executionProof. If the async write
    // or ledger commit failed, preserves the real error instead of masking it as cancellation.
    auto finalizeCancel = [&]() -> ReconBatchResult {
        if (!flushPendingWrite()) {
            out.ok = false;
            out.canceled = false;
            return out;
        }
        populateProof();
        out.ok = false;
        out.canceled = true;
        out.errorText = QStringLiteral("Canceled");
        return out;
    };

    try {
        for (int slabIdx = 0; slabIdx < totalSlabs; ++slabIdx) {
            if (cancelFlag && cancelFlag->load()) {
                return finalizeCancel();
            }
            if (!info.isSessionV1Archive &&
                !verifyDatasetIdentityOnDisk(info.directory, info.directory,
                                             {QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1}, &out.errorText)) {
                flushPendingWrite();
                out.slicesWritten = 0;
                out.slicesSkipped = 0;
                out.totalSlices = 0;
                return out;
            }
            const int zStart = slabIdx * slabStep;
            const int slabNz = std::min(slabStep, totalNz - zStart);

            // Only skip slabs provably committed to THIS job generation with matching on-disk TIFF structure + SHA-256.
            const bool allPresent =
                exportOpts.skipExistingSlabs && hasMatchingMeta &&
                helical::verifyCommittedSlabOnDisk(ledger, outDirCopy, prefixCopy, zStart, slabNz, nx, ny, bitDepthCopy);
            if (allPresent) {
                for (int k = 0; k < slabNz; ++k) skippedIndices.push_back(zStart + k);
                out.slicesSkipped += slabNz;
                if (progressCb) {
                    ReconProgress pr;
                    pr.completedSlabs = slabIdx + 1;
                    pr.totalSlabs = totalSlabs;
                    pr.completedSlices = out.slicesWritten + out.slicesSkipped;
                    pr.totalSlices = totalNz;
                    pr.stageText = QStringLiteral("Skipped intact slab %1/%2").arg(slabIdx + 1).arg(totalSlabs);
                    progressCb(pr);
                }
                continue;
            }

            const double slabCenterZ = roi.zMinMm + (static_cast<double>(zStart) + 0.5 * slabNz) * effGeom.voxelHeightMm;
            int rowsNeeded[2] = {0, std::max(0, effGeom.detRows - 1)};
            if (!isSinogram2D && effGeom.modality != ReconModality::Laminography) {
                tomographicModels probeTm;
                if (!detail::configureLeapUnifiedGeometry(probeTm, effGeom, effGeom.detRows, effGeom.vCenterPx, 0,
                                                          nx, ny, slabNz, effGeom.voxelWidthMm, effGeom.voxelHeightMm,
                                                          roi.centerXMm(), roi.centerYMm(), slabCenterZ,
                                                          useGpu, gpuId, &out.errorText)) {
                    flushPendingWrite();
                    return out;
                }
                probeTm.params.set_offsetScan(effGeom.offsetScan);
                if (probeTm.params.rowRangeNeededForBackprojection(0, slabNz - 1, rowsNeeded)) {
                    rowsNeeded[0] = std::clamp(rowsNeeded[0] - 4, 0, effGeom.detRows - 1);
                    rowsNeeded[1] = std::clamp(rowsNeeded[1] + 4, rowsNeeded[0], effGeom.detRows - 1);
                }
            }
            const int subRows = rowsNeeded[1] - rowsNeeded[0] + 1;
            const double subCenterRow = effGeom.vCenterPx - static_cast<double>(rowsNeeded[0]);

            std::vector<float> projSlab;
            if (isSinogram2D) {
                if (!helical::verifyFileMatchesRecord(info.framePaths.first(), expectedFrameRecords.front(), &out.errorText) ||
                    !loadSingleSinogram2DAttenuation(info, effGeom, darkField, airField, &projSlab, &out.errorText) ||
                    !helical::verifyFileMatchesRecord(info.framePaths.first(), expectedFrameRecords.front(), &out.errorText)) {
                    flushPendingWrite();
                    return out;
                }
            } else {
                const int winSize = std::max(2, sched.prefetchQueueDepth);
                const int readers = std::clamp(sched.ioReaderThreads, 1, winSize);
                helical::ParallelProjectionStream stream(
                    info.toHelicalScanInfo(), effGeom.toHelicalParams(), allViews,
                    /*binFactor=*/1, profile, /*populateCache=*/false,
                    cancelFlag, /*forceExactFloat32Cache=*/true,
                    sched.batchProjCacheBudgetBytes, readers, winSize, &expectedFrameRecords);

                projSlab.assign(
                    static_cast<std::size_t>(numAngles) * static_cast<std::size_t>(subRows) *
                        static_cast<std::size_t>(effGeom.detCols),
                    0.0f);
                const std::size_t viewStride =
                    static_cast<std::size_t>(subRows) * static_cast<std::size_t>(effGeom.detCols);

                for (int i = 0; i < numAngles; ++i) {
                    invokeLeapProjLoopHookIfSet(slabIdx, i, /*beforeStreamNext=*/false);
                    if (cancelFlag && cancelFlag->load()) {
                        return finalizeCancel();
                    }
                    invokeLeapProjLoopHookIfSet(slabIdx, i, /*beforeStreamNext=*/true);
                    std::shared_ptr<const std::vector<float>> fp;
                    QString ioErr;
                    if (!stream.next(static_cast<std::size_t>(i), &fp, &ioErr) || !fp) {
                        if ((cancelFlag && cancelFlag->load()) &&
                            (ioErr.isEmpty() || ioErr == QStringLiteral("Canceled"))) {
                            return finalizeCancel();
                        }
                        flushPendingWrite();
                        out.errorText = ioErr.isEmpty() ? QStringLiteral("Projection load failed at view %1").arg(i) : ioErr;
                        return out;
                    }
                    convertRawFrameToAttenuationSlab(fp->data(), darkPtr, airField.data(),
                                                     effGeom.detRows, effGeom.detCols, rowsNeeded[0], rowsNeeded[1],
                                                     effGeom.verticalFlip, effGeom.darkFlat.perViewAirDriftNorm,
                                                     effGeom.darkFlat.airBorderWidthPx,
                                                     projSlab.data() + static_cast<std::size_t>(i) * viewStride);
                }
            }

            if (!applyRingRemovalToSlab(projSlab.data(), numAngles, subRows, effGeom.detCols,
                                        effGeom.artifacts.ring, &out.errorText) ||
                !applyBeamHardeningToSlab(projSlab.data(), numAngles, subRows, effGeom.detCols,
                                          effGeom.artifacts.bhc, &out.errorText)) {
                flushPendingWrite();
                return out;
            }

            tomographicModels tm;
            if (!detail::configureLeapUnifiedGeometry(tm, effGeom, subRows, subCenterRow, rowsNeeded[0],
                                                      nx, ny, slabNz, effGeom.voxelWidthMm, effGeom.voxelHeightMm,
                                                      roi.centerXMm(), roi.centerYMm(), slabCenterZ,
                                                      useGpu, gpuId, &out.errorText)) {
                flushPendingWrite();
                return out;
            }

            auto volSlab = std::make_shared<std::vector<float>>(
                static_cast<std::size_t>(slabNz) * static_cast<std::size_t>(ny) * static_cast<std::size_t>(nx), 0.0f);
            if (!detail::executeLeapPhase2Reconstruction(tm, effGeom, subRows, subCenterRow, rowsNeeded[0],
                                                         nx, ny, slabNz, effGeom.voxelWidthMm, effGeom.voxelHeightMm,
                                                         roi.centerXMm(), roi.centerYMm(), slabCenterZ,
                                                         projSlab.data(), volSlab->data(), useGpu, gpuId,
                                                         cancelFlag, &out.errorText)) {
                if ((cancelFlag && cancelFlag->load()) &&
                    (out.errorText.isEmpty() || out.errorText == QStringLiteral("Canceled"))) {
                    return finalizeCancel();
                }
                flushPendingWrite();
                return out;
            }

            if (!flushPendingWrite()) return out;

            // Explicit value-capture async writer (strictly NO `[&]` capture across loop iterations!).
            auto writeSlabFn = [volSlab, outDirCopy, prefixCopy, bitDepthCopy, fMin, fMax, voxWCopy,
                                writerThreadsCopy, zStart, slabNz, nx, ny, trackMetadata]() -> SlabWriteResult {
                SlabWriteResult res;
                res.slabNz = slabNz;
                const std::size_t sliceCount = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
                std::vector<helical::CommittedSliceRecord> recs(static_cast<std::size_t>(slabNz));
                std::atomic<int> nextSlice{0};
                std::mutex errMtx;
                QString firstErr;
                const int nThreads = std::min(writerThreadsCopy, slabNz);
                std::vector<std::thread> threads;
                threads.reserve(static_cast<std::size_t>(nThreads));
                for (int t = 0; t < nThreads; ++t) {
                    threads.emplace_back([&]() {
                        while (true) {
                            const int k = nextSlice.fetch_add(1);
                            if (k >= slabNz) break;
                            const QString p = QDir(outDirCopy).filePath(
                                QStringLiteral("%1%2.tiff").arg(prefixCopy).arg(zStart + k, 5, 10, QLatin1Char('0')));
                            const float *ptr = volSlab->data() + static_cast<std::size_t>(k) * sliceCount;
                            QString err;
                            bool ok = (bitDepthCopy == OutputBitDepth::UInt16)
                                          ? helical::saveSliceTiffUInt16(p, ptr, nx, ny, fMin, fMax, voxWCopy, &err)
                                          : helical::saveSliceTiffFloat32(p, ptr, nx, ny, voxWCopy, &err);
                            if (ok && trackMetadata) {
                                ok = helical::computeSliceFileRecord(p, &recs[static_cast<std::size_t>(k)], &err);
                            }
                            if (!ok) {
                                std::lock_guard<std::mutex> lk(errMtx);
                                if (firstErr.isEmpty()) firstErr = err;
                            }
                        }
                    });
                }
                for (auto &th : threads) th.join();
                res.error = firstErr;
                if (firstErr.isEmpty() && trackMetadata) {
                    res.committed.reserve(static_cast<std::size_t>(slabNz));
                    for (int k = 0; k < slabNz; ++k) {
                        res.committed.emplace_back(zStart + k, std::move(recs[static_cast<std::size_t>(k)]));
                    }
                }
                return res;
            };

            if (sched.asyncDoubleBufferWrite) {
                pendingWrite = std::async(std::launch::async, std::move(writeSlabFn));
            } else {
                if (!commitWrittenSlab(writeSlabFn())) return out;
            }

            if (progressCb) {
                ReconProgress pr;
                pr.completedSlabs = slabIdx + 1;
                pr.totalSlabs = totalSlabs;
                pr.completedSlices = out.slicesWritten + out.slicesSkipped + (sched.asyncDoubleBufferWrite ? slabNz : 0);
                pr.totalSlices = totalNz;
                pr.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
                if (pr.completedSlices > 0 && pr.completedSlices < totalNz) {
                    pr.etaSec = pr.elapsedSec * static_cast<double>(totalNz - pr.completedSlices) /
                                static_cast<double>(pr.completedSlices);
                }
                pr.stageText = QStringLiteral("CBCT slab %1/%2 (%3/%4 slices)")
                                   .arg(slabIdx + 1).arg(totalSlabs).arg(pr.completedSlices).arg(totalNz);
                progressCb(pr);
            }
        }
        if (!flushPendingWrite()) return out;
        if (!info.isSessionV1Archive &&
            !verifyDatasetIdentityOnDisk(info.directory, info.directory,
                                         {QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1}, &out.errorText)) {
            out.slicesWritten = 0;
            out.slicesSkipped = 0;
            out.totalSlices = 0;
            return out;
        }
        populateProof();
        out.ok = true;
        out.elapsedSec = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
    } catch (const std::bad_alloc &) {
        flushPendingWrite();
        out.errorText = QStringLiteral("Out of host memory during CBCT batch reconstruction");
    }
    return out;
}

namespace detail {

void setLeapBatchProjectionLoopHookForTest(std::function<void(int slabIdx, int viewIdx, bool beforeStreamNext)> hook) {
    std::lock_guard<std::mutex> lk(leapProjLoopHookMutex());
    leapProjLoopHookStorage() = std::move(hook);
}

} // namespace detail

} // namespace ct::recon
