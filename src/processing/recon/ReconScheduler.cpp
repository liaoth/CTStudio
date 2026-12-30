#include "processing/recon/ReconScheduler.h"

#include "processing/helical/HelicalScheduler.h"

#include <QString>

#include <algorithm>
#include <cmath>
#include <thread>

namespace ct::recon {
namespace {

constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::uint64_t kGiB = 1024ULL * kMiB;

int roundDownMultiple(int val, int mult) {
    if (mult <= 1 || val < mult) return std::max(1, val);
    return (val / mult) * mult;
}

std::uint64_t computeHostReserveBytes(std::uint64_t freeRamBytes) {
    if (freeRamBytes == 0) return 0;
    if (freeRamBytes >= 8ULL * kGiB) return 3584ULL * kMiB;
    const std::uint64_t quarter = freeRamBytes / 4ULL;
    const std::uint64_t half = freeRamBytes / 2ULL;
    return std::min(3584ULL * kMiB, std::max(quarter, std::min(512ULL * kMiB, half)));
}

// Conservative estimate of detector rows required by a CBCT Z-slab of `slabNz` slices,
// including cone-beam divergence across the XY ROI footprint plus ramp/SF padding rows.
int estimateCbctRowsForSlab(const ReconGeometry &geom, const ReconRoiBox &roi, int slabNz) {
    const int detRows = std::max(1, geom.detRows);
    const double sod = std::max(1.0, geom.sodMm);
    const double sdd = std::max(sod + 1.0, geom.sddMm);
    const double rObj = 0.5 * std::hypot(std::max(1.0, roi.widthMm()), std::max(1.0, roi.heightMm()));
    const double minDist = std::max(sod * 0.2, sod - rObj);
    const double maxMag = sdd / minDist;
    const double slabHeightMm = static_cast<double>(std::max(1, slabNz)) * std::max(1e-4, geom.voxelHeightMm);
    const double zSpanAbs = std::max(std::abs(roi.zMinMm), std::abs(roi.zMaxMm));
    // Cone-beam vertical spread from finite XY radius at worst-case z + slab height
    const double coneSpreadMm = (zSpanAbs * (sdd / minDist - sdd / (sod + rObj)));
    const double totalDetMm = slabHeightMm * maxMag + coneSpreadMm;
    const int rows = static_cast<int>(std::ceil(totalDetMm / std::max(1e-4, geom.pixelHeightMm))) + 16;
    return std::clamp(rows, 1, detRows);
}

std::uint64_t estimateCbctHostBytes(const ReconGeometry &geom,
                                    const ReconRoiBox &roi,
                                    int slabNz,
                                    int numWriteBufs,
                                    bool isFloat32,
                                    std::uint64_t sliceBytes,
                                    std::uint64_t writeSliceBytes,
                                    std::uint64_t oneFrameBytes,
                                    int prefetchDepth) {
    const std::uint64_t nz = static_cast<std::uint64_t>(std::max(1, slabNz));
    const std::uint64_t bufs = static_cast<std::uint64_t>(std::max(1, numWriteBufs));
    const std::uint64_t writeBytes = bufs * nz * writeSliceBytes;

    // LEAP host volume slab (float32 ZYX)
    const std::uint64_t leapVolBytes = nz * sliceBytes;
    // LEAP host projection slab [numAngles * slabRows * detCols * float32];
    // when Half-Fan offsetScan is active, prepareOffsetScanPaddedSlab holds a symmetrically padded copy simultaneously.
    const int slabRows = estimateCbctRowsForSlab(geom, roi, slabNz);
    const std::uint64_t leapProjBytes =
        static_cast<std::uint64_t>(std::max(1, geom.totalFrames)) *
        static_cast<std::uint64_t>(slabRows) *
        static_cast<std::uint64_t>(std::max(1, geom.detCols)) * sizeof(float);
    std::uint64_t offsetPadBytes = 0;
    if (geom.offsetScan) {
        const double asym = std::abs((static_cast<double>(std::max(1, geom.detCols) - 1) - geom.uCorPx) - geom.uCorPx);
        const std::uint64_t padCols = static_cast<std::uint64_t>(geom.detCols) +
                                      static_cast<std::uint64_t>(std::ceil(asym));
        offsetPadBytes = static_cast<std::uint64_t>(std::max(1, geom.totalFrames)) *
                         static_cast<std::uint64_t>(slabRows) * padCols * sizeof(float);
    }
    // Streaming reader prefetch window + 2 active consumer frames
    const std::uint64_t streamBytes =
        static_cast<std::uint64_t>(std::max(1, prefetchDepth) + 2) * oneFrameBytes;
    // LEAP internal temporary copy / filter scratch (~1.25x active projections when filtering)
    const std::uint64_t activeProjBytes = std::max(leapProjBytes, offsetPadBytes);
    const std::uint64_t filterScratch = activeProjBytes / 4ULL;
    const std::uint64_t extraU16 = isFloat32 ? 0ULL : (std::min<std::uint64_t>(64ULL, nz) * sliceBytes);
    return writeBytes + leapVolBytes + leapProjBytes + offsetPadBytes + filterScratch + streamBytes + extraU16;
}

std::uint64_t estimateCbctVramBytes(const ReconGeometry &geom,
                                    const ReconRoiBox &roi,
                                    int slabNz,
                                    std::uint64_t sliceBytes) {
    const std::uint64_t nz = static_cast<std::uint64_t>(std::max(1, slabNz));
    const int slabRows = estimateCbctRowsForSlab(geom, roi, slabNz);
    const std::uint64_t leapVolBytes = nz * sliceBytes;
    std::uint64_t effCols = static_cast<std::uint64_t>(std::max(1, geom.detCols));
    if (geom.offsetScan) {
        const double asym = std::abs((static_cast<double>(std::max(1, geom.detCols) - 1) - geom.uCorPx) - geom.uCorPx);
        effCols += static_cast<std::uint64_t>(std::ceil(asym));
    }
    const std::uint64_t leapProjBytes =
        static_cast<std::uint64_t>(std::max(1, geom.totalFrames)) *
        static_cast<std::uint64_t>(slabRows) * effCols * sizeof(float);
    // LEAP allocates projection buffer + filtered/padded FFT scratch + volume buffer + CUDA context
    return leapVolBytes + leapProjBytes + (leapProjBytes / 2ULL) + 384ULL * kMiB;
}

} // namespace

HardwareCaps probeUnifiedHardwareCaps() {
    HardwareCaps caps = helical::probeHardwareCaps();
#ifdef CT_LEAP_CUDA
    caps.cudaCompiled = true;
#endif
    return caps;
}

HardwareSchedule computeUnifiedHardwareSchedule(const HardwareCaps &caps,
                                                const ReconGeometry &geom,
                                                const ReconRoiBox &roi,
                                                HardwareProfile profile,
                                                const HardwareOverrides &overrides,
                                                OutputBitDepth bitDepth,
                                                ReconBackendKind requestedBackend) {
    if (geom.modality == ReconModality::Helical &&
        requestedBackend != ReconBackendKind::LeapCuda &&
        requestedBackend != ReconBackendKind::LeapCpu) {
        const HardwareProfile effProfile =
            (requestedBackend == ReconBackendKind::NativeKatsevichCpu) ? HardwareProfile::CpuOnly : profile;
        return helical::computeHardwareSchedule(
            caps, geom.toHelicalParams(), roi.toHelicalRoi(), effProfile, overrides, bitDepth);
    }

    HardwareSchedule sched;
    sched.profile = profile;

    const int nx = std::max(16, roi.nx(geom.voxelWidthMm));
    const int ny = std::max(16, roi.ny(geom.voxelWidthMm));
    const double effVoxH = (geom.modality == ReconModality::Laminography) ? geom.voxelWidthMm : geom.voxelHeightMm;
    const int totalNz = std::max(1, roi.nz(effVoxH));
    const bool isClFullVolIter =
        (geom.modality == ReconModality::Laminography && geom.clAlgorithm == ClReconAlgorithm::OsSartTv);
    const int cores = std::max(1, caps.logicalCpuCores);
    const bool isFloat32 = (bitDepth == OutputBitDepth::Float32);

    const std::uint64_t sliceBytes =
        static_cast<std::uint64_t>(nx) * static_cast<std::uint64_t>(ny) * sizeof(float);
    const std::uint64_t writeSliceBytes = isFloat32
        ? sliceBytes
        : (static_cast<std::uint64_t>(nx) * static_cast<std::uint64_t>(ny) * sizeof(std::uint16_t));
    const std::uint64_t oneFrameBytes =
        static_cast<std::uint64_t>(std::max(1, geom.detRows)) *
        static_cast<std::uint64_t>(std::max(1, geom.detCols)) * sizeof(float);

#ifdef CT_LEAP_CUDA
    constexpr bool kLeapCudaBuilt = true;
#else
    constexpr bool kLeapCudaBuilt = false;
#endif
    const bool forceCpu = (profile == HardwareProfile::CpuOnly) ||
                          (requestedBackend == ReconBackendKind::LeapCpu);
    const bool canUseGpu = !forceCpu && kLeapCudaBuilt && !caps.gpus.empty();

    const bool hasRamInfo = (caps.freeRamBytes > 0);
    const std::uint64_t hostReserve = computeHostReserveBytes(caps.freeRamBytes);
    const std::uint64_t usableHostRam =
        (caps.freeRamBytes > hostReserve) ? (caps.freeRamBytes - hostReserve) : 0ULL;

    int computedNz = std::min(32, totalNz);
    if (canUseGpu) {
        sched.useGpu = true;
        std::vector<GpuDeviceInfo> sorted = caps.gpus;
        std::sort(sorted.begin(), sorted.end(), [](const GpuDeviceInfo &a, const GpuDeviceInfo &b) {
            return a.freeVramBytes > b.freeVramBytes;
        });
        sched.activeGpuIds.push_back(sorted.front().deviceId);

        const std::uint64_t freeVram = sorted.front().freeVramBytes;
        double vramFrac = 0.75;
        std::uint64_t minReserve = 1536ULL * kMiB;
        int maxSlabCap = 4096;
        if (profile == HardwareProfile::Balanced) {
            vramFrac = 0.55;
            minReserve = 2048ULL * kMiB;
            maxSlabCap = 2048;
        } else if (profile == HardwareProfile::SafeLowVram) {
            vramFrac = 0.30;
            minReserve = 2048ULL * kMiB;
            maxSlabCap = 512;
        }

        const std::uint64_t vramBudget = (freeVram > minReserve)
            ? std::min(static_cast<std::uint64_t>(static_cast<double>(freeVram) * vramFrac),
                       freeVram - minReserve)
            : (512ULL * kMiB);

        // Binary search largest slabNz whose VRAM requirement fits inside vramBudget
        int lo = 1;
        int hi = std::min(maxSlabCap, totalNz);
        int bestGpuNz = 1;
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            if (estimateCbctVramBytes(geom, roi, mid, sliceBytes) <= vramBudget) {
                bestGpuNz = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        computedNz = (bestGpuNz >= 16 && bestGpuNz < totalNz) ? roundDownMultiple(bestGpuNz, 16) : bestGpuNz;

        if (profile == HardwareProfile::AutoMaximize) {
            sched.ioReaderThreads = std::clamp(cores / 2, 2, 8);
            sched.tiffWriterThreads = std::clamp(cores / 2, 3, 8);
            sched.cpuWorkerThreads = std::max(2, cores - 2);
            sched.prefetchQueueDepth = std::clamp(sched.ioReaderThreads * 2, 4, 16);
        } else if (profile == HardwareProfile::Balanced) {
            sched.ioReaderThreads = std::clamp(cores / 3, 2, 4);
            sched.tiffWriterThreads = std::clamp(cores / 3, 2, 4);
            sched.cpuWorkerThreads = std::max(2, cores / 2);
            sched.prefetchQueueDepth = 6;
        } else {
            sched.ioReaderThreads = 2;
            sched.tiffWriterThreads = 2;
            sched.cpuWorkerThreads = std::max(2, cores / 3);
            sched.prefetchQueueDepth = 4;
        }
    } else {
        sched.useGpu = false;
        computedNz = std::clamp(std::min(32, totalNz), 1, 32);
        sched.ioReaderThreads = std::clamp(cores / 4, 1, 4);
        sched.tiffWriterThreads = std::clamp(cores / 4, 2, 4);
        sched.cpuWorkerThreads =
            (profile == HardwareProfile::Balanced) ? std::max(1, cores / 2) : std::max(1, cores - 1);
        sched.prefetchQueueDepth = 2;
    }

    if (overrides.overrideReaderThreads) sched.ioReaderThreads = std::clamp(overrides.readerThreads, 1, 16);
    if (overrides.overrideWriterThreads) sched.tiffWriterThreads = std::clamp(overrides.writerThreads, 1, 16);
    if (overrides.overrideCpuThreads) sched.cpuWorkerThreads = std::clamp(overrides.cpuThreads, 1, 64);

    if (hasRamInfo && oneFrameBytes > 0) {
        const std::uint64_t prefetchBudget = usableHostRam / 8ULL;
        const int maxPrefetch = static_cast<int>(prefetchBudget / std::max<std::uint64_t>(1, oneFrameBytes));
        sched.prefetchQueueDepth = std::clamp(sched.prefetchQueueDepth, 2, std::max(2, maxPrefetch));
    }

    auto findMaxHostSlab = [&](int maxCand, int prefetchDepth) {
        int lo = 1;
        int hi = std::max(1, maxCand);
        int best = 0;
        while (lo <= hi) {
            const int mid = lo + (hi - lo) / 2;
            const std::uint64_t req = estimateCbctHostBytes(
                geom, roi, mid, 1, isFloat32, sliceBytes, writeSliceBytes, oneFrameBytes, prefetchDepth);
            if (req <= usableHostRam) {
                best = mid;
                lo = mid + 1;
            } else {
                hi = mid - 1;
            }
        }
        return best;
    };

    if (isClFullVolIter) {
        // 3D CL OS-SART+TV couples all Z layers via oblique rays: splitting into independent Z-slabs
        // causes severe slab-boundary discontinuities and intensity blowups. Always solve full volume jointly.
        sched.slabNz = totalNz;
    } else if (overrides.overrideSlabNz) {
        sched.slabNz = std::clamp(overrides.slabNz, 1, totalNz);
    } else if (hasRamInfo) {
        int fit = findMaxHostSlab(computedNz, sched.prefetchQueueDepth);
        if (fit <= 0) {
            sched.prefetchQueueDepth = 2;
            fit = findMaxHostSlab(computedNz, sched.prefetchQueueDepth);
        }
        if (fit <= 0) {
            sched.slabNz = 1;
        } else {
            sched.slabNz = (fit >= 16 && fit < totalNz) ? roundDownMultiple(fit, 16) : fit;
        }
    } else {
        sched.slabNz = std::max(1, computedNz);
    }

    // Strict runtime coupling: readerThreads <= prefetchQueueDepth
    sched.ioReaderThreads = std::min(sched.ioReaderThreads, std::max(1, sched.prefetchQueueDepth));

    const std::uint64_t singleHostReq = estimateCbctHostBytes(
        geom, roi, sched.slabNz, 1, isFloat32, sliceBytes, writeSliceBytes, oneFrameBytes, sched.prefetchQueueDepth);
    const std::uint64_t doubleHostReq = estimateCbctHostBytes(
        geom, roi, sched.slabNz, 2, isFloat32, sliceBytes, writeSliceBytes, oneFrameBytes, sched.prefetchQueueDepth);

    if (hasRamInfo && singleHostReq > usableHostRam) {
        sched.memoryInsufficient = true;
        sched.asyncDoubleBufferWrite = false;
        sched.batchProjCacheBudgetBytes = 0;
        sched.estimatedHostRamBytes = singleHostReq;
        sched.memoryWarning = QStringLiteral(
            "Insufficient host RAM for LEAP CBCT %1 slabNz=%2: requires %3 GiB (usable %4 GiB / free %5 GiB). "
            "Reduce ROI, switch to 16-bit output, or lower slab size.")
                                  .arg(isFloat32 ? QStringLiteral("Float32") : QStringLiteral("UInt16"))
                                  .arg(sched.slabNz)
                                  .arg(static_cast<double>(singleHostReq) / static_cast<double>(kGiB), 0, 'f', 2)
                                  .arg(static_cast<double>(usableHostRam) / static_cast<double>(kGiB), 0, 'f', 2)
                                  .arg(static_cast<double>(caps.freeRamBytes) / static_cast<double>(kGiB), 0, 'f', 2);
    } else {
        const std::uint64_t headroom = hasRamInfo ? std::min<std::uint64_t>(512ULL * kMiB, usableHostRam / 8ULL) : 0ULL;
        sched.asyncDoubleBufferWrite =
            hasRamInfo && (profile != HardwareProfile::SafeLowVram) && (usableHostRam >= doubleHostReq + headroom);
        const std::uint64_t slabHostUsed = sched.asyncDoubleBufferWrite ? doubleHostReq : singleHostReq;
        if (hasRamInfo && usableHostRam > slabHostUsed + headroom) {
            const std::uint64_t remRam = usableHostRam - slabHostUsed - headroom;
            const double frac = (profile == HardwareProfile::AutoMaximize) ? 0.55
                                : (profile == HardwareProfile::Balanced)   ? 0.35
                                                                           : 0.15;
            sched.batchProjCacheBudgetBytes = std::min<std::uint64_t>(
                static_cast<std::uint64_t>(static_cast<double>(remRam) * frac),
                32ULL * kGiB);
        } else {
            sched.batchProjCacheBudgetBytes = 0;
        }
        sched.estimatedHostRamBytes = slabHostUsed + sched.batchProjCacheBudgetBytes;
    }

    sched.estimatedVramPerGpuBytes =
        sched.useGpu ? estimateCbctVramBytes(geom, roi, sched.slabNz, sliceBytes) : 0ULL;

    const QString fmtTag = isFloat32 ? QStringLiteral("32f") : QStringLiteral("16b");
    if (sched.useGpu && !sched.activeGpuIds.empty()) {
        QString gpuName = QStringLiteral("GPU%1").arg(sched.activeGpuIds.front());
        for (const auto &g : caps.gpus) {
            if (g.deviceId == sched.activeGpuIds.front()) {
                gpuName = QStringLiteral("GPU%1 %2").arg(g.deviceId).arg(g.name);
                break;
            }
        }
        sched.summaryText = QStringLiteral("LEAP CUDA [%1] | %2 slabNz=%3 (~%4 GB VRAM, ~%5 GB RAM) | IO=%6R/%7W (%8)")
                                .arg(gpuName)
                                .arg(fmtTag)
                                .arg(sched.slabNz)
                                .arg(static_cast<double>(sched.estimatedVramPerGpuBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(static_cast<double>(sched.estimatedHostRamBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(sched.asyncDoubleBufferWrite ? QStringLiteral("2xAsyncW") : QStringLiteral("1xW"));
    } else {
        sched.summaryText = QStringLiteral("LEAP CPU (%1 threads) | %2 slabNz=%3 (~%4 GB RAM) | IO=%5R/%6W (%7)")
                                .arg(sched.cpuWorkerThreads)
                                .arg(fmtTag)
                                .arg(sched.slabNz)
                                .arg(static_cast<double>(sched.estimatedHostRamBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(sched.asyncDoubleBufferWrite ? QStringLiteral("2xAsyncW") : QStringLiteral("1xW"));
    }
    if (sched.memoryInsufficient) {
        sched.summaryText += QStringLiteral(" | [LOW RAM]");
    }
    return sched;
}

} // namespace ct::recon
