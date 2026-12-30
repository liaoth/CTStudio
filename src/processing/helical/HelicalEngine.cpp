#include "processing/helical/HelicalEngine.h"

#include "Logging.h"
#include "diagnostics/DiagnosticRegistry.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/helical/HelicalScheduler.h"

#include "processing/helical/HelicalCudaBridge.h"

#include <QDir>
#include <QElapsedTimer>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <future>
#include <mutex>
#include <queue>
#include <thread>

namespace ct::helical {
namespace {

struct LastRunSnapshot {
    std::mutex mu;
    QString backend = QStringLiteral("idle");
    QString hardwareSummary;
    int lastSliceWidth = 0;
    int lastSliceHeight = 0;
    int lastTotalSlices = 0;
    double lastCorPx = 0.0;
    double lastElapsedSec = 0.0;
    QString lastError;
};

LastRunSnapshot &lastRunSnapshot() {
    static LastRunSnapshot s;
    return s;
}

struct HelicalWindowStats {
    float minVal = 0.0f;
    float maxVal = 0.0f;
    float p001Val = 0.0f;
    float p01Val = 0.0f;
    float p995Val = 0.0f;
    float p9995Val = 0.0f;
};

HelicalWindowStats computeHelicalWindowStats(const std::vector<float> &pix) {
    HelicalWindowStats st;
    if (pix.empty()) return st;
    float mn = 0.0f, mx = 0.0f;
    bool hasFinite = false;
    std::vector<float> sample;
    const std::size_t step = std::max<std::size_t>(1, pix.size() / 262144);
    sample.reserve(pix.size() / step + 1);
    for (std::size_t i = 0; i < pix.size(); ++i) {
        const float v = pix[i];
        if (!std::isfinite(v)) continue;
        if (!hasFinite) { mn = mx = v; hasFinite = true; }
        else { mn = std::min(mn, v); mx = std::max(mx, v); }
        if (i % step == 0) sample.push_back(v);
    }
    if (!hasFinite || sample.empty()) return st;
    std::sort(sample.begin(), sample.end());
    const std::size_t n = sample.size();
    const auto pct = [&](double q) {
        return sample[std::min<std::size_t>(n - 1, static_cast<std::size_t>(q * static_cast<double>(n - 1)))];
    };
    st.minVal = mn;
    st.maxVal = mx;
    st.p001Val = pct(0.001);
    st.p01Val = pct(0.01);
    st.p995Val = pct(0.995);
    st.p9995Val = pct(0.9995);
    return st;
}

void computeSliceStats(const std::vector<float> &pix,
                       float *outMin,
                       float *outMax,
                       float *outP01,
                       float *outP995) {
    const HelicalWindowStats st = computeHelicalWindowStats(pix);
    *outMin = st.minVal;
    *outMax = st.maxVal;
    *outP01 = st.p01Val;
    *outP995 = st.p995Val;
}

} // namespace

ReconSliceResult reconstructSingleSlice(const DatasetScanInfo &info,
                                        const HelicalGeometryParams &params,
                                        const HelicalRoiBox &roi,
                                        const std::vector<float> &airField,
                                        double zMm,
                                        HardwareProfile profile,
                                        const std::atomic<bool> *cancelFlag,
                                        const ProgressCallback &progressCb,
                                        const std::vector<CommittedSliceRecord> *expectedFrameRecords) {
    QElapsedTimer timer;
    timer.start();
    ReconSliceResult res;
    res.zMm = zMm;
    res.uCorPx = params.uCorPx;

    const int nx = roi.nx(params.voxelSizeMm);
    const int ny = roi.ny(params.voxelSizeMm);
    if (nx <= 0 || ny <= 0) {
        res.errorText = QStringLiteral("Invalid ROI dimensions");
        return res;
    }
    if (!validateAirFieldSize(params, airField, &res.errorText)) {
        return res;
    }

    const KatsevichTables tables = buildKatsevichTables(params, roi);
    int kLo = 0, kHi = 0;
    computeRequiredViewRange(params, roi, zMm, zMm, &kLo, &kHi);
    const int nViews = kHi - kLo + 1;
    const HardwareCaps caps = probeHardwareCaps();
    const HardwareSchedule sched = computeHardwareSchedule(caps, params, roi, profile);

    res.width = nx;
    res.height = ny;
    res.pixels.assign(static_cast<std::size_t>(nx) * ny, 0.0f);

    const double zMin = zMm - 0.5 * params.voxelSizeMm;
    bool gpuDone = false;

    std::vector<int> fetchIndices;
    fetchIndices.reserve(static_cast<std::size_t>(nViews + 1));
    for (int j = 0; j < nViews; ++j) fetchIndices.push_back(kLo + j);
    fetchIndices.push_back(std::min(params.totalFrames - 1, kLo + nViews));

    const bool usePreviewCache = !(expectedFrameRecords && !expectedFrameRecords->empty());
#ifdef CT_HELICAL_CUDA
    if (sched.useGpu && !sched.activeGpuIds.empty()) {
        std::string gpuErr;
        cuda::HelicalCudaSession sess;
        if (sess.initialize(sched.activeGpuIds.front(), detail::toCudaCfg(params, tables),
                            detail::toCudaTables(tables), airField.data(), nx, ny, 1, &gpuErr)) {
            ParallelProjectionStream stream(info, params, fetchIndices, 1, profile, usePreviewCache, cancelFlag,
                                            /*forceExactFloat32Cache=*/!usePreviewCache, 0,
                                            sched.ioReaderThreads, sched.prefetchQueueDepth, expectedFrameRecords);
            std::shared_ptr<const std::vector<float>> f0;
            if (!stream.next(0, &f0, &res.errorText) || !sess.uploadAndPreprocess(f0->data(), 0, &gpuErr)) {
                if (res.errorText.isEmpty()) res.errorText = QString::fromStdString(gpuErr);
                return res;
            }
            int prevSlot = 0;
            for (int j = 0; j < nViews; ++j) {
                if (cancelFlag && cancelFlag->load()) {
                    res.errorText = QStringLiteral("Canceled");
                    return res;
                }
                const int k = kLo + j;
                std::shared_ptr<const std::vector<float>> f1;
                if (!stream.next(static_cast<std::size_t>(j + 1), &f1, &res.errorText)) return res;
                const int nextSlot = 1 - prevSlot;
                if (!sess.uploadAndPreprocess(f1->data(), nextSlot, &gpuErr)) {
                    res.errorText = QString::fromStdString(gpuErr);
                    return res;
                }
                double ang = 0.0, zSrc = 0.0;
                computeViewPose(params, k, &ang, &zSrc);
                if (!sess.filterAndBackprojectSlab(prevSlot, nextSlot, ang, zSrc, roi.xMinMm, roi.yMinMm, zMin,
                                                   params.voxelSizeMm, tables.uCorPx, &gpuErr)) {
                    res.errorText = QString::fromStdString(gpuErr);
                    return res;
                }
                prevSlot = nextSlot;
                if (progressCb && ((j + 1) % 40 == 0 || j + 1 == nViews)) {
                    ReconProgress pr;
                    pr.completedSlabs = 0;
                    pr.totalSlabs = 1;
                    pr.currentView = j + 1;
                    pr.slabViews = nViews;
                    pr.elapsedSec = static_cast<double>(timer.elapsed()) * 0.001;
                    pr.msPerView = (pr.elapsedSec * 1000.0) / static_cast<double>(j + 1);
                    const int hitPct = static_cast<int>(100.0 * static_cast<double>(stream.cacheHits()) /
                                                        std::max<std::size_t>(1, static_cast<std::size_t>(j + 2)));
                    pr.stageText = QStringLiteral("GPU preview (%1/%2 · %3T I/O · RAM hit %4%)")
                                       .arg(j + 1).arg(nViews).arg(stream.readerThreadsUsed()).arg(hitPct);
                    progressCb(pr);
                }
            }
            if (!sess.downloadVolume(res.pixels.data(), 1, &gpuErr)) {
                res.errorText = QString::fromStdString(gpuErr);
                return res;
            }
            const int hitPct = static_cast<int>(100.0 * static_cast<double>(stream.cacheHits()) /
                                                std::max<std::size_t>(1, stream.totalFrames()));
            res.backendUsed = QStringLiteral("CUDA GPU%1 · %2T I/O (RAM %3%)")
                                  .arg(sched.activeGpuIds.front())
                                  .arg(stream.readerThreadsUsed())
                                  .arg(hitPct);
            gpuDone = true;
        } else {
            ct::logging::warn("helical", "CUDA init failed ({}), falling back to CPU", gpuErr);
        }
    }
#endif

    if (!gpuDone) {
        ParallelProjectionStream stream(info, params, fetchIndices, 1, profile, usePreviewCache, cancelFlag,
                                        /*forceExactFloat32Cache=*/!usePreviewCache, 0,
                                        sched.ioReaderThreads, sched.prefetchQueueDepth, expectedFrameRecords);
        std::shared_ptr<const std::vector<float>> f0, f1;
        std::vector<float> p0, p1, filt;
        if (!stream.next(0, &f0, &res.errorText)) return res;
        preprocessProjectionCpu(f0->data(), airField.data(), params, &p0);
        for (int j = 0; j < nViews; ++j) {
            if (cancelFlag && cancelFlag->load()) {
                res.errorText = QStringLiteral("Canceled");
                return res;
            }
            const int k = kLo + j;
            if (!stream.next(static_cast<std::size_t>(j + 1), &f1, &res.errorText)) return res;
            preprocessProjectionCpu(f1->data(), airField.data(), params, &p1);
            filterPairKatsevichCpu(p0.data(), p1.data(), params, tables, sched.cpuWorkerThreads, &filt);
            double ang = 0.0, zSrc = 0.0;
            computeViewPose(params, k, &ang, &zSrc);
            backprojectViewCpu(filt.data(), params, ang, zSrc, roi.xMinMm, roi.yMinMm, zMin, params.voxelSizeMm,
                               nx, ny, 1, tables.uCorPx, sched.cpuWorkerThreads, res.pixels.data());
            p0.swap(p1);
            if (progressCb && ((j + 1) % 20 == 0 || j + 1 == nViews)) {
                ReconProgress pr;
                pr.currentView = j + 1;
                pr.slabViews = nViews;
                pr.elapsedSec = static_cast<double>(timer.elapsed()) * 0.001;
                pr.stageText = QStringLiteral("CPU preview (%1/%2 · %3T I/O)").arg(j + 1).arg(nViews).arg(stream.readerThreadsUsed());
                progressCb(pr);
            }
        }
        res.backendUsed = QStringLiteral("CPU (%1T)").arg(sched.cpuWorkerThreads);
    }

    computeSliceStats(res.pixels, &res.minVal, &res.maxVal, &res.p01Val, &res.p995Val);
    res.elapsedSec = static_cast<double>(timer.elapsed()) * 0.001;
    res.ok = true;

    {
        std::lock_guard<std::mutex> lk(lastRunSnapshot().mu);
        lastRunSnapshot().backend = res.backendUsed;
        lastRunSnapshot().lastSliceWidth = nx;
        lastRunSnapshot().lastSliceHeight = ny;
        lastRunSnapshot().lastCorPx = params.uCorPx;
        lastRunSnapshot().lastElapsedSec = res.elapsedSec;
        lastRunSnapshot().lastError.clear();
    }
    return res;
}

ReconBatchResult reconstructVolumeBatch(const DatasetScanInfo &info,
                                        const HelicalGeometryParams &params,
                                        const HelicalRoiBox &roi,
                                        const std::vector<float> &airField,
                                        const HelicalExportOptions &exportOpts,
                                        HardwareProfile profile,
                                        const HardwareOverrides &overrides,
                                        const std::atomic<bool> *cancelFlag,
                                        const ProgressCallback &progressCb) {
    QElapsedTimer totalTimer;
    totalTimer.start();
    ReconBatchResult res;
    res.outputDir = exportOpts.outputDir;

    const int nx = roi.nx(params.voxelSizeMm);
    const int ny = roi.ny(params.voxelSizeMm);
    const int totalSlices = roi.nz(params.voxelSizeMm);
    res.totalSlices = totalSlices;
    if (nx <= 0 || ny <= 0 || totalSlices <= 0) {
        res.errorText = QStringLiteral("Invalid ROI dimensions");
        return res;
    }
    if (!validateAirFieldSize(params, airField, &res.errorText)) {
        return res;
    }

    const HardwareCaps caps = probeHardwareCaps();
    const HardwareSchedule sched = computeHardwareSchedule(caps, params, roi, profile, overrides, exportOpts.bitDepth);
    res.backendUsed = sched.summaryText;
    if (sched.memoryInsufficient) {
        res.errorText = sched.memoryWarning;
        return res;
    }

    // Verify resume compatibility BEFORE creating/overwriting recon_metadata.json or modifying outputDir
    bool hasMatchingResumeMeta = false;
    float savedResumeFMin = exportOpts.floatMin;
    float savedResumeFMax = exportOpts.floatMax;
    OfflineSlabLedger ledger;
    QString verifiedContentDigest, verifiedJobSig;
    std::vector<CommittedSliceRecord> expectedFrameRecords;
    if (exportOpts.skipExistingSlabs) {
        if (!verifyResumeCompatibility(exportOpts.outputDir, info, params, roi, airField, exportOpts,
                                       &hasMatchingResumeMeta, &savedResumeFMin, &savedResumeFMax, &res.errorText,
                                       &ledger, &verifiedContentDigest, &verifiedJobSig, &expectedFrameRecords)) {
            return res;
        }
    }
    if (expectedFrameRecords.empty()) {
        bool allReadable = false;
        verifiedContentDigest = computeHelicalProjectionContentDigest(info, params.totalFrames, &allReadable, &expectedFrameRecords);
        if (!allReadable || expectedFrameRecords.empty()) {
            res.errorText = QStringLiteral("Failed to read projection files for input verification");
            return res;
        }
    }

    QDir().mkpath(exportOpts.outputDir);
    // Free any preview/COR projection cache before full-volume batch export so slab staging gets full RAM
    clearProjectionMemoryCache();

    // Optional auto-estimate global linear 16-bit mapping window from middle preview slice
    float fMin = exportOpts.floatMin;
    float fMax = exportOpts.floatMax;
    const bool hasCommittedMeta = hasMatchingResumeMeta && !ledger.committedSlices.empty() && (savedResumeFMax > savedResumeFMin);
    if (exportOpts.bitDepth == OutputBitDepth::UInt16 && exportOpts.autoEstimateWindow) {
        if (hasCommittedMeta && ledger.autoWindowVerificationVersion >= kVerifiedAutoWindowVersion) {
            fMin = savedResumeFMin; fMax = savedResumeFMax;
        } else {
            const double zLo = roi.zMinMm + 0.5 * params.voxelSizeMm, zHi = std::max(zLo, roi.zMaxMm - 0.5 * params.voxelSizeMm);
            std::vector<double> probeZs;
            if (totalSlices <= 1 || zHi <= zLo + 1e-6) { probeZs = {roi.centerZMm()}; } else {
                const std::vector<double> fracs = (totalSlices <= 4)
                    ? std::vector<double>{0.15, 0.50, 0.85} : std::vector<double>{0.10, 0.30, 0.50, 0.70, 0.90};
                for (double f : fracs) {
                    const double z = std::clamp(roi.zMinMm + f * (roi.zMaxMm - roi.zMinMm), zLo, zHi);
                    if (probeZs.empty() || std::abs(z - probeZs.back()) > 0.25 * params.voxelSizeMm) probeZs.push_back(z);
                }
            }
            if (progressCb) {
                ReconProgress p; p.totalSlices = totalSlices;
                p.stageText = QStringLiteral("Auto-estimating 16-bit window (%1 Z probes)...").arg(probeZs.size());
                progressCb(p);
            }
            std::vector<HelicalWindowStats> wStats;
            for (double pz : probeZs) {
                if (cancelFlag && cancelFlag->load()) { res.canceled = true; res.errorText = QStringLiteral("Canceled"); return res; }
                const ReconSliceResult probe = reconstructSingleSlice(info, params, roi, airField, pz, profile, cancelFlag, nullptr, &expectedFrameRecords);
                if (!probe.ok) { clearProjectionMemoryCache(); res.canceled = (cancelFlag && cancelFlag->load()); res.errorText = probe.errorText; return res; }
                wStats.push_back(computeHelicalWindowStats(probe.pixels));
            }
            clearProjectionMemoryCache();
            float estMin = exportOpts.floatMin, estMax = exportOpts.floatMax;
            if (!wStats.empty()) {
                float gMax = wStats[0].maxVal, gP995 = wStats[0].p995Val, gP9995 = wStats[0].p9995Val;
                for (std::size_t i = 1; i < wStats.size(); ++i) {
                    gMax = std::max(gMax, wStats[i].maxVal); gP995 = std::max(gP995, wStats[i].p995Val); gP9995 = std::max(gP9995, wStats[i].p9995Val);
                }
                estMin = 0.0f;
                const float spikeCap = std::max({gP9995 * 2.5f, gP995 * 4.0f, 0.05f});
                estMax = std::max(estMin + 1e-4f, std::max({gP9995 * 1.25f, std::min(gMax * 1.12f, spikeCap), gP995 * 1.35f}));
            }
            if (hasCommittedMeta) {
                if (!windowsMatchWithinTolerance(savedResumeFMin, savedResumeFMax, estMin, estMax)) {
                    res.errorText = formatLegacyAutoWindowMismatchError(savedResumeFMin, savedResumeFMax, estMin, estMax);
                    return res;
                }
                fMin = savedResumeFMin; fMax = savedResumeFMax;
            } else { fMin = estMin; fMax = estMax; }
            ledger.autoWindowVerificationVersion = kVerifiedAutoWindowVersion;
        }
    }
    res.usedFloatMin = fMin;
    res.usedFloatMax = fMax;

    const KatsevichTables tables = buildKatsevichTables(params, roi);
    const int slabNz = std::max(1, sched.slabNz);
    const int numSlabs = (totalSlices + slabNz - 1) / slabNz;

    const bool trackMeta = exportOpts.writeMetadataJson || exportOpts.skipExistingSlabs;
    QJsonObject baseMetaRoot;
    std::mutex metaMu;
    std::vector<int> skippedIdx, recomputedIdx;
    if (trackMeta) {
        res.metadataJsonPath = QDir(exportOpts.outputDir).filePath(QStringLiteral("recon_metadata.json"));
        baseMetaRoot = buildReconMetadataJsonObject(info, params, roi, airField, exportOpts, sched, fMin, fMax,
                                                    totalSlices, verifiedContentDigest, verifiedJobSig);
        if (!hasMatchingResumeMeta || !exportOpts.skipExistingSlabs || ledger.committedSlices.empty()) {
            ledger.runGeneration = generateOfflineRunGeneration(); ledger.committedSlices.clear();
            ledger.autoWindowVerificationVersion =
                (exportOpts.bitDepth == OutputBitDepth::UInt16 && exportOpts.autoEstimateWindow) ? kVerifiedAutoWindowVersion : 0;
            QJsonObject initRoot = baseMetaRoot; writeOfflineSlabLedgerToJson(&initRoot, ledger);
            if (!writeMetadataJsonAtomic(res.metadataJsonPath, initRoot, &res.errorText)) return res;
        }
    } else if (!invalidateStaleMetadataForOverwrite(exportOpts.outputDir, &res.errorText)) return res;

    auto slicePathFor = [&](int iz) {
        return QDir(exportOpts.outputDir).filePath(QStringLiteral("%1%2.tiff").arg(exportOpts.filePrefix).arg(iz, 5, 10, QLatin1Char('0')));
    };
    std::atomic<int> nextSlab{0}, completedSlabs{0}, writtenSlices{0}, skippedSlices{0};
    std::atomic<bool> failed{false};
    std::mutex errMu;
    QString firstError;
    auto setError = [&](const QString &e) { std::lock_guard<std::mutex> lk(errMu); if (firstError.isEmpty()) firstError = e; failed.store(true); };

    const int numWorkers = sched.useGpu ? static_cast<int>(sched.activeGpuIds.size()) : 1;
    res.backendUsed = sched.summaryText;

    const OfflineSlabLedger initialLedger = ledger;
    const HelicalSlabStreamHook testStreamHook = snapshotHelicalSlabStreamHookForTest();
    auto verifiedBatchCache = (sched.batchProjCacheBudgetBytes > 0)
                                  ? std::make_shared<VerifiedProjectionCache>(sched.batchProjCacheBudgetBytes)
                                  : std::shared_ptr<VerifiedProjectionCache>{};
    auto workerLoop = [&](int workerIdx) {
#ifdef CT_HELICAL_CUDA
        std::unique_ptr<cuda::HelicalCudaSession> gpuSess;
        const int gpuId = sched.useGpu ? sched.activeGpuIds[static_cast<std::size_t>(workerIdx)] : -1;
        if (sched.useGpu) {
            gpuSess = std::make_unique<cuda::HelicalCudaSession>();
            std::string initErr;
            if (!gpuSess->initialize(gpuId, detail::toCudaCfg(params, tables),
                                     detail::toCudaTables(tables), airField.data(), nx, ny, slabNz, &initErr)) {
                setError(QString::fromStdString(initErr));
                return;
            }
        }
#else
        (void)workerIdx;
#endif

        const std::size_t sliceStride = static_cast<std::size_t>(nx) * static_cast<std::size_t>(ny);
        const bool isU16Out = (exportOpts.bitDepth == OutputBitDepth::UInt16);
        const bool useDoubleBuf = sched.asyncDoubleBufferWrite;
        const int numWriteBufs = useDoubleBuf ? 2 : 1;
        const int chunkNzMax = std::min(slabNz, 128);
        const int readersPerWorker = std::max(1, sched.ioReaderThreads / std::max(1, numWorkers));
        const int writersPerWorker = std::max(1, sched.tiffWriterThreads / std::max(1, numWorkers));
        const float invSpan = (fMax > fMin) ? (65535.0f / (fMax - fMin)) : 1.0f;

        // Compact staging buffers (uint16 = half RAM for 16-bit export; float32 for 32-bit export)
        std::vector<std::vector<std::uint16_t>> u16WriteBufs(static_cast<std::size_t>(numWriteBufs));
        std::vector<std::vector<float>> f32WriteBufs(static_cast<std::size_t>(numWriteBufs));
        std::vector<float> chunkFloat;
        try {
            if (isU16Out) {
                for (int b = 0; b < numWriteBufs; ++b) {
                    u16WriteBufs[static_cast<std::size_t>(b)].resize(static_cast<std::size_t>(slabNz) * sliceStride);
                }
                if (sched.useGpu) chunkFloat.resize(static_cast<std::size_t>(chunkNzMax) * sliceStride);
                else chunkFloat.resize(static_cast<std::size_t>(slabNz) * sliceStride);
            } else {
                for (int b = 0; b < numWriteBufs; ++b) {
                    f32WriteBufs[static_cast<std::size_t>(b)].resize(static_cast<std::size_t>(slabNz) * sliceStride);
                }
            }
        } catch (const std::bad_alloc &) {
            setError(QStringLiteral("Out of host memory allocating slab staging buffers (slabNz=%1, %2x%3, %4)")
                         .arg(slabNz).arg(nx).arg(ny).arg(isU16Out ? QStringLiteral("UInt16") : QStringLiteral("Float32")));
            return;
        }

        std::thread pendingWriteThread;
        auto joinPendingWrite = [&]() {
            if (pendingWriteThread.joinable()) pendingWriteThread.join();
        };
        struct WriteJoinGuard {
            std::thread &th;
            ~WriteJoinGuard() { if (th.joinable()) th.join(); }
        } writeGuard{pendingWriteThread};
        int curBufIdx = 0;

        while (!failed.load() && !(cancelFlag && cancelFlag->load())) {
            const int s = nextSlab.fetch_add(1);
            if (s >= numSlabs) break;

            const int zIdx0 = s * slabNz;
            const int curNz = std::min(slabNz, totalSlices - zIdx0);

            if (exportOpts.skipExistingSlabs && hasMatchingResumeMeta &&
                verifyCommittedSlabOnDisk(initialLedger, exportOpts.outputDir, exportOpts.filePrefix,
                                          zIdx0, curNz, nx, ny, exportOpts.bitDepth)) {
                { std::lock_guard<std::mutex> lk(metaMu); for (int k = 0; k < curNz; ++k) skippedIdx.push_back(zIdx0 + k); }
                skippedSlices.fetch_add(curNz);
                const int doneS = completedSlabs.fetch_add(1) + 1;
                if (progressCb) {
                    ReconProgress pr;
                    pr.completedSlabs = doneS;
                    pr.totalSlabs = numSlabs;
                    pr.completedSlices = writtenSlices.load() + skippedSlices.load();
                    pr.totalSlices = totalSlices;
                    pr.elapsedSec = static_cast<double>(totalTimer.elapsed()) * 0.001;
                    pr.stageText = QStringLiteral("Skipped existing slab %1/%2").arg(doneS).arg(numSlabs);
                    progressCb(pr);
                }
                continue;
            }

            QElapsedTimer slabTimer;
            slabTimer.start();
            const double z0 = roi.zMinMm + static_cast<double>(zIdx0) * params.voxelSizeMm;
            const double z1 = z0 + static_cast<double>(curNz) * params.voxelSizeMm;
            int kLo = 0, kHi = 0;
            computeRequiredViewRange(params, roi, z0, z1, &kLo, &kHi);
            const int nViews = kHi - kLo + 1;

            std::vector<int> fetchIndices;
            fetchIndices.reserve(static_cast<std::size_t>(nViews + 1));
            for (int j = 0; j < nViews; ++j) fetchIndices.push_back(kLo + j);
            fetchIndices.push_back(std::min(params.totalFrames - 1, kLo + nViews));

            const bool enableCache = (verifiedBatchCache != nullptr);
            if (testStreamHook) testStreamHook(s, -1);
            ParallelProjectionStream stream(info, params, fetchIndices, 1, profile, enableCache, cancelFlag,
                                            /*forceExactFloat32Cache=*/true,
                                            sched.batchProjCacheBudgetBytes, readersPerWorker,
                                            sched.prefetchQueueDepth, &expectedFrameRecords, verifiedBatchCache);

            std::size_t slabCacheHits = 0;
            std::size_t slabTotalFetches = 1;
#ifdef CT_HELICAL_CUDA
            if (gpuSess) {
                gpuSess->resetVolume();
                std::string gErr; QString ioErr; bool streamCanceled = false;
                std::shared_ptr<const std::vector<float>> f0;
                if (testStreamHook) testStreamHook(s, 0);
                if (!stream.next(0, &f0, &ioErr, &streamCanceled)) { if (!streamCanceled) setError(ioErr); return; }
                if (!gpuSess->uploadAndPreprocess(f0->data(), 0, &gErr)) { setError(QString::fromStdString(gErr)); return; }
                int prevSlot = 0;
                for (int j = 0; j < nViews; ++j) {
                    if (failed.load() || (cancelFlag && cancelFlag->load())) return;
                    const int k = kLo + j;
                    std::shared_ptr<const std::vector<float>> f1;
                    if (testStreamHook) testStreamHook(s, j + 1);
                    if (!stream.next(static_cast<std::size_t>(j + 1), &f1, &ioErr, &streamCanceled)) { if (!streamCanceled) setError(ioErr); return; }
                    const int nextSlot = 1 - prevSlot;
                    if (!gpuSess->uploadAndPreprocess(f1->data(), nextSlot, &gErr)) { setError(QString::fromStdString(gErr)); return; }
                    double ang = 0.0, zSrc = 0.0;
                    computeViewPose(params, k, &ang, &zSrc);
                    if (!gpuSess->filterAndBackprojectSlab(prevSlot, nextSlot, ang, zSrc, roi.xMinMm, roi.yMinMm, z0,
                                                           params.voxelSizeMm, tables.uCorPx, &gErr)) { setError(QString::fromStdString(gErr)); return; }
                    prevSlot = nextSlot;
                    if (progressCb && ((j + 1) % 60 == 0 || j + 1 == nViews)) {
                        ReconProgress pr;
                        pr.completedSlabs = completedSlabs.load();
                        pr.totalSlabs = numSlabs;
                        pr.completedSlices = writtenSlices.load() + skippedSlices.load();
                        pr.totalSlices = totalSlices;
                        pr.currentView = j + 1;
                        pr.slabViews = nViews;
                        pr.elapsedSec = static_cast<double>(totalTimer.elapsed()) * 0.001;
                        pr.msPerView = static_cast<double>(slabTimer.elapsed()) / static_cast<double>(j + 1);
                        pr.liveFreeVramBytes = cuda::queryFreeVramBytes(gpuId);
                        const int hitPct = static_cast<int>(100.0 * static_cast<double>(stream.cacheHits()) /
                                                            std::max<std::size_t>(1, static_cast<std::size_t>(j + 2)));
                        pr.stageText = QStringLiteral("Slab %1/%2 (GPU%3 · %4T I/O · F32 RAM %5% · view %6/%7)")
                                           .arg(s + 1).arg(numSlabs).arg(gpuId).arg(stream.readerThreadsUsed())
                                           .arg(hitPct).arg(j + 1).arg(nViews);
                        progressCb(pr);
                    }
                }
                slabCacheHits = stream.cacheHits();
                slabTotalFetches = std::max<std::size_t>(1, stream.totalFrames());

                // Wait for any previous slab writing into this buffer slot before overwriting it
                joinPendingWrite();
                if (failed.load()) return;

                // Download from GPU in bounded chunks (avoids 21 GB float32 host spikes on 32 GB GPUs!)
                if (isU16Out) {
                    auto &dstU16 = u16WriteBufs[static_cast<std::size_t>(curBufIdx)];
                    for (int cz = 0; cz < curNz; cz += chunkNzMax) {
                        const int nCh = std::min(chunkNzMax, curNz - cz);
                        if (!gpuSess->downloadVolumeSliceRange(chunkFloat.data(), cz, nCh, &gErr)) {
                            setError(QString::fromStdString(gErr));
                            return;
                        }
                        // Parallel float32 -> uint16 quantization across writersPerWorker threads
                        std::atomic<int> nextQ{0};
                        std::vector<std::thread> qThreads;
                        qThreads.reserve(static_cast<std::size_t>(writersPerWorker));
                        for (int t = 0; t < writersPerWorker; ++t) {
                            qThreads.emplace_back([&]() {
                                while (true) {
                                    const int lz = nextQ.fetch_add(1);
                                    if (lz >= nCh) break;
                                    const float *src = chunkFloat.data() + static_cast<std::size_t>(lz) * sliceStride;
                                    std::uint16_t *dst = dstU16.data() + static_cast<std::size_t>(cz + lz) * sliceStride;
                                    for (std::size_t i = 0; i < sliceStride; ++i) {
                                        const float sc = std::clamp((src[i] - fMin) * invSpan, 0.0f, 65535.0f);
                                        dst[i] = static_cast<std::uint16_t>(sc + 0.5f);
                                    }
                                }
                            });
                        }
                        for (auto &qt : qThreads) qt.join();
                    }
                } else {
                    auto &dstF32 = f32WriteBufs[static_cast<std::size_t>(curBufIdx)];
                    if (!gpuSess->downloadVolumeSliceRange(dstF32.data(), 0, curNz, &gErr)) {
                        setError(QString::fromStdString(gErr));
                        return;
                    }
                }
            } else
#endif
            {
                joinPendingWrite();
                if (failed.load()) return;
                float *cpuVolPtr = isU16Out ? chunkFloat.data() : f32WriteBufs[static_cast<std::size_t>(curBufIdx)].data();
                std::fill(cpuVolPtr, cpuVolPtr + static_cast<std::size_t>(curNz) * sliceStride, 0.0f);
                std::shared_ptr<const std::vector<float>> f0, f1;
                std::vector<float> p0, p1, filt;
                QString err; bool streamCanceled = false;
                if (testStreamHook) testStreamHook(s, 0);
                if (!stream.next(0, &f0, &err, &streamCanceled)) { if (!streamCanceled) setError(err); return; }
                preprocessProjectionCpu(f0->data(), airField.data(), params, &p0);
                for (int j = 0; j < nViews; ++j) {
                    if (failed.load() || (cancelFlag && cancelFlag->load())) return;
                    const int k = kLo + j;
                    if (testStreamHook) testStreamHook(s, j + 1);
                    if (!stream.next(static_cast<std::size_t>(j + 1), &f1, &err, &streamCanceled)) { if (!streamCanceled) setError(err); return; }
                    preprocessProjectionCpu(f1->data(), airField.data(), params, &p1);
                    filterPairKatsevichCpu(p0.data(), p1.data(), params, tables, sched.cpuWorkerThreads, &filt);
                    double ang = 0.0, zSrc = 0.0;
                    computeViewPose(params, k, &ang, &zSrc);
                    backprojectViewCpu(filt.data(), params, ang, zSrc, roi.xMinMm, roi.yMinMm, z0, params.voxelSizeMm,
                                       nx, ny, curNz, tables.uCorPx, sched.cpuWorkerThreads, cpuVolPtr);
                    p0.swap(p1);
                }
                if (isU16Out) {
                    auto &dstU16 = u16WriteBufs[static_cast<std::size_t>(curBufIdx)];
                    for (int iz = 0; iz < curNz; ++iz) {
                        const float *src = cpuVolPtr + static_cast<std::size_t>(iz) * sliceStride;
                        std::uint16_t *dst = dstU16.data() + static_cast<std::size_t>(iz) * sliceStride;
                        for (std::size_t i = 0; i < sliceStride; ++i) {
                            const float sc = std::clamp((src[i] - fMin) * invSpan, 0.0f, 65535.0f);
                            dst[i] = static_cast<std::uint16_t>(sc + 0.5f);
                        }
                    }
                }
                slabCacheHits = stream.cacheHits();
                slabTotalFetches = std::max<std::size_t>(1, stream.totalFrames());
            }

            // Launch multi-threaded TIFF write (async double-buffered when host RAM allows!)
            // Capture ALL per-slab loop locals (including nViews!) explicitly by value so the async
            // write thread never accesses stack variables whose iteration scope has already ended.
            const int writeBufIdx = curBufIdx;
            const double slabMsPerView = static_cast<double>(slabTimer.elapsed()) / static_cast<double>(std::max(1, nViews));
            const int slabHitPct = static_cast<int>(100.0 * static_cast<double>(slabCacheHits) / static_cast<double>(slabTotalFetches));
            auto runSlabWrite = [&failed, &u16WriteBufs, &f32WriteBufs, &params, &slicePathFor, &setError,
                                 &writtenSlices, &skippedSlices, &completedSlabs, &progressCb, &totalTimer,
                                 &metaMu, &ledger, &recomputedIdx, &baseMetaRoot, &res, &exportOpts, trackMeta,
                                 writersPerWorker, isU16Out, sliceStride, nx, ny, numSlabs, totalSlices,
                                 writeBufIdx, zIdx0, curNz, nViews, slabMsPerView, slabHitPct]() {
                std::atomic<int> nextWrite{0};
                std::vector<std::thread> writers;
                writers.reserve(static_cast<std::size_t>(writersPerWorker));
                for (int w = 0; w < writersPerWorker; ++w) {
                    writers.emplace_back([&]() {
                        while (!failed.load()) {
                            const int iz = nextWrite.fetch_add(1);
                            if (iz >= curNz) break;
                            QString wErr;
                            const QString outPath = slicePathFor(zIdx0 + iz);
                            bool ok = false;
                            if (isU16Out) {
                                const std::uint16_t *ptr =
                                    u16WriteBufs[static_cast<std::size_t>(writeBufIdx)].data() +
                                    static_cast<std::size_t>(iz) * sliceStride;
                                ok = saveSliceTiffUInt16Raw(outPath, ptr, nx, ny, params.voxelSizeMm, &wErr);
                            } else {
                                const float *ptr =
                                    f32WriteBufs[static_cast<std::size_t>(writeBufIdx)].data() +
                                    static_cast<std::size_t>(iz) * sliceStride;
                                ok = saveSliceTiffFloat32(outPath, ptr, nx, ny, params.voxelSizeMm, &wErr);
                            }
                            if (!ok) {
                                setError(wErr);
                                return;
                            }
                        }
                    });
                }
                for (auto &tw : writers) tw.join();
                if (failed.load()) return;
                if (trackMeta) {
                    std::lock_guard<std::mutex> lk(metaMu);
                    QString cErr;
                    if (!computeAndCommitSlabSlices(res.metadataJsonPath, baseMetaRoot, &ledger,
                                                    exportOpts.outputDir, exportOpts.filePrefix,
                                                    zIdx0, curNz, &cErr)) { setError(cErr); return; }
                    for (int k = 0; k < curNz; ++k) recomputedIdx.push_back(zIdx0 + k);
                }
                writtenSlices.fetch_add(curNz);
                const int doneS = completedSlabs.fetch_add(1) + 1;
                if (progressCb) {
                    const double elapsed = static_cast<double>(totalTimer.elapsed()) * 0.001;
                    const double eta = doneS > 0 ? (elapsed / static_cast<double>(doneS)) * (numSlabs - doneS) : 0.0;
                    ReconProgress pr;
                    pr.completedSlabs = doneS;
                    pr.totalSlabs = numSlabs;
                    pr.completedSlices = writtenSlices.load() + skippedSlices.load();
                    pr.totalSlices = totalSlices;
                    pr.currentView = nViews;
                    pr.slabViews = nViews;
                    pr.elapsedSec = elapsed;
                    pr.etaSec = eta;
                    pr.msPerView = slabMsPerView;
                    pr.stageText = QStringLiteral("Completed slab %1/%2 (%3/%4 slices · F32 RAM %5%)")
                                       .arg(doneS).arg(numSlabs).arg(pr.completedSlices).arg(totalSlices).arg(slabHitPct);
                    progressCb(pr);
                }
            };

            if (useDoubleBuf) {
                pendingWriteThread = std::thread(std::move(runSlabWrite));
                curBufIdx = 1 - curBufIdx;
            } else {
                runSlabWrite();
            }
        }
        joinPendingWrite();
    };

    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(numWorkers));
    for (int w = 0; w < numWorkers; ++w) workers.emplace_back(workerLoop, w);
    for (auto &th : workers) th.join();
    verifiedBatchCache.reset();

    res.slicesWritten = writtenSlices.load();
    res.slicesSkipped = skippedSlices.load();
    res.elapsedSec = static_cast<double>(totalTimer.elapsed()) * 0.001;
    res.canceled = !failed.load() && (cancelFlag && cancelFlag->load());
    res.errorText = firstError;
    res.ok = !failed.load() && !res.canceled;
    if (trackMeta && (res.ok || res.canceled)) {
        populateExecutionProofFromLedger(&res.executionProof, info.directory, verifiedJobSig, verifiedContentDigest,
                                         nx, ny, totalSlices, exportOpts.bitDepth, ledger, skippedIdx, recomputedIdx);
    }

    {
        auto &snap = lastRunSnapshot();
        std::lock_guard<std::mutex> lk(snap.mu);
        snap.backend = res.backendUsed; snap.hardwareSummary = sched.summaryText;
        snap.lastSliceWidth = nx; snap.lastSliceHeight = ny; snap.lastTotalSlices = totalSlices;
        snap.lastCorPx = params.uCorPx; snap.lastElapsedSec = res.elapsedSec; snap.lastError = res.errorText;
    }
    ct::logging::info("helical", "Batch recon finished: ok={} canceled={} written={} skipped={} in {:.1f}s ({})",
                      res.ok, res.canceled, res.slicesWritten, res.slicesSkipped, res.elapsedSec, sched.summaryText.toStdString());
    return res;
}

void registerHelicalDiagnosticProvider() {
    ct::diag::DiagnosticRegistry::instance().registerProvider(
        QStringLiteral("helical_recon"), []() -> std::vector<ct::diag::DiagnosticAttachment> {
            const HardwareCaps caps = probeHardwareCaps();
            constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;
            QJsonObject obj;
            obj.insert(QStringLiteral("cudaCompiled"), caps.cudaCompiled);
            obj.insert(QStringLiteral("gpuCount"), static_cast<int>(caps.gpus.size()));
            obj.insert(QStringLiteral("logicalCpuCores"), caps.logicalCpuCores);
            obj.insert(QStringLiteral("totalRamGB"), static_cast<double>(caps.totalRamBytes) / kGiB);
            obj.insert(QStringLiteral("freeRamGB"), static_cast<double>(caps.freeRamBytes) / kGiB);
            if (!caps.gpus.empty()) {
                obj.insert(QStringLiteral("primaryGpu"), caps.gpus.front().name);
                obj.insert(QStringLiteral("primaryGpuFreeVramGB"), static_cast<double>(caps.gpus.front().freeVramBytes) / kGiB);
            }
            {
                auto &snap = lastRunSnapshot();
                std::lock_guard<std::mutex> lk(snap.mu);
                obj.insert(QStringLiteral("lastBackend"), snap.backend);
                obj.insert(QStringLiteral("lastSliceShape"), QStringLiteral("%1x%2").arg(snap.lastSliceWidth).arg(snap.lastSliceHeight));
                obj.insert(QStringLiteral("lastTotalSlices"), snap.lastTotalSlices);
                obj.insert(QStringLiteral("lastCorPx"), snap.lastCorPx);
                obj.insert(QStringLiteral("lastElapsedSec"), snap.lastElapsedSec);
                obj.insert(QStringLiteral("lastError"), ct::diag::redactSensitiveText(snap.lastError));
            }
            ct::diag::DiagnosticAttachment att;
            att.entryName = QStringLiteral("helical_recon_status.json");
            att.content = QJsonDocument(obj).toJson(QJsonDocument::Indented);
            att.textRedaction = true;
            return {att};
        });
}

void clearHelicalProjectionCache() { clearProjectionMemoryCache(); }

} // namespace ct::helical
