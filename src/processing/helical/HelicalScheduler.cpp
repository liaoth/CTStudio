#include "processing/helical/HelicalScheduler.h"

#ifdef CT_HELICAL_CUDA
#include "processing/helical/HelicalCuda.h"
#endif

#include <QString>

#include <algorithm>
#include <cmath>
#include <thread>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ct::helical {
namespace {

constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
constexpr std::uint64_t kGiB = 1024ULL * kMiB;

int roundDownMultiple(int val, int mult) {
    if (mult <= 1 || val < mult) return std::max(1, val);
    return (val / mult) * mult;
}

std::uint64_t estimateFilterWorkspaceBytes(int detRows, int detCols, int rebinRows) {
    // d_air + d_p0 + d_p1 + d_diff + d_rebin + d_fftBuf + d_filt + lookup tables + cuFFT plan
    const std::uint64_t det = static_cast<std::uint64_t>(std::max(1, detRows)) *
                              static_cast<std::uint64_t>(std::max(1, detCols));
    const std::uint64_t reb = static_cast<std::uint64_t>(std::max(1, rebinRows)) *
                              static_cast<std::uint64_t>(std::max(1, detCols));
    int nFft = 1;
    while (nFft < 3 * std::max(1, detCols)) nFft <<= 1;
    const std::uint64_t fftBytes =
        static_cast<std::uint64_t>(std::max(1, rebinRows)) * static_cast<std::uint64_t>(nFft) * sizeof(float) * 2ULL;
    const std::uint64_t detArrays = det * sizeof(float) * 11ULL;
    const std::uint64_t rebArrays = reb * sizeof(float) * 4ULL;
    // Add 256 MiB headroom for cuFFT workspace and CUDA runtime context
    return detArrays + rebArrays + fftBytes + 256ULL * kMiB;
}

std::uint64_t computeHostReserveBytes(std::uint64_t freeRamBytes) {
    if (freeRamBytes == 0) return 0;
    if (freeRamBytes >= 8ULL * kGiB) return 3584ULL * kMiB; // Keep >= 3.5 GiB for OS + UI on >= 8 GiB hosts
    const std::uint64_t quarter = freeRamBytes / 4ULL;
    const std::uint64_t half = freeRamBytes / 2ULL;
    return std::min(3584ULL * kMiB, std::max(quarter, std::min(512ULL * kMiB, half)));
}

std::uint64_t estimateRequiredHostBytes(int slabNz,
                                        int numWriteBufs,
                                        bool useGpu,
                                        bool isFloat32,
                                        std::uint64_t nWorkers,
                                        std::uint64_t sliceBytes,
                                        std::uint64_t writeSliceBytes,
                                        std::uint64_t oneFrameBytes,
                                        int prefetchDepth) {
    const std::uint64_t nz = static_cast<std::uint64_t>(std::max(1, slabNz));
    const std::uint64_t bufs = static_cast<std::uint64_t>(std::max(1, numWriteBufs));
    const std::uint64_t workers = std::max<std::uint64_t>(1, nWorkers);
    const std::uint64_t writeBytesPerWorker = bufs * nz * writeSliceBytes;

    std::uint64_t scratchPerWorker = 0;
    if (!isFloat32) {
        const std::uint64_t scratchNz = useGpu ? std::min<std::uint64_t>(128ULL, nz) : nz;
        scratchPerWorker = scratchNz * sliceBytes;
    }
    // CPU path also keeps p0, p1, filt working projections per worker
    const std::uint64_t cpuWorkPerWorker = useGpu ? 0ULL : (3ULL * oneFrameBytes);
    // Ring/in-flight prefetch window + 2 active frames (f0, f1) held by consumer per worker
    const std::uint64_t prefetchBytes =
        static_cast<std::uint64_t>(std::max(1, prefetchDepth) + 2) * oneFrameBytes * workers;
    return (writeBytesPerWorker + scratchPerWorker + cpuWorkPerWorker) * workers + prefetchBytes;
}

int findMaxFittingSlabNz(int maxCandidateNz,
                         bool useGpu,
                         bool isFloat32,
                         std::uint64_t nWorkers,
                         std::uint64_t sliceBytes,
                         std::uint64_t writeSliceBytes,
                         std::uint64_t oneFrameBytes,
                         int prefetchDepth,
                         std::uint64_t usableHostRam) {
    int lo = 1;
    int hi = std::max(1, maxCandidateNz);
    int best = 0;
    while (lo <= hi) {
        const int mid = lo + (hi - lo) / 2;
        const std::uint64_t req = estimateRequiredHostBytes(
            mid, 1, useGpu, isFloat32, nWorkers, sliceBytes, writeSliceBytes, oneFrameBytes, prefetchDepth);
        if (req <= usableHostRam) {
            best = mid;
            lo = mid + 1;
        } else {
            hi = mid - 1;
        }
    }
    return best;
}

} // namespace

HardwareCaps probeHardwareCaps() {
    HardwareCaps caps;
    caps.logicalCpuCores = std::max(1, static_cast<int>(std::thread::hardware_concurrency()));

#ifdef _WIN32
    MEMORYSTATUSEX mem{};
    mem.dwLength = sizeof(mem);
    if (GlobalMemoryStatusEx(&mem)) {
        caps.totalRamBytes = static_cast<std::uint64_t>(mem.ullTotalPhys);
        caps.freeRamBytes = static_cast<std::uint64_t>(mem.ullAvailPhys);
    }
#endif

#ifdef CT_HELICAL_CUDA
    caps.cudaCompiled = true;
    for (const auto &d : cuda::probeCudaDevices()) {
        GpuDeviceInfo info;
        info.deviceId = d.deviceId;
        info.name = QString::fromStdString(d.name);
        info.ccMajor = d.ccMajor;
        info.ccMinor = d.ccMinor;
        info.totalVramBytes = d.totalVramBytes;
        info.freeVramBytes = d.freeVramBytes;
        caps.gpus.push_back(std::move(info));
    }
#else
    caps.cudaCompiled = false;
#endif
    return caps;
}

HardwareSchedule computeHardwareSchedule(const HardwareCaps &caps,
                                         const HelicalGeometryParams &geom,
                                         const HelicalRoiBox &roi,
                                         HardwareProfile profile,
                                         const HardwareOverrides &overrides,
                                         OutputBitDepth bitDepth) {
    HardwareSchedule sched;
    sched.profile = profile;

    const int nx = std::max(16, roi.nx(geom.voxelSizeMm));
    const int ny = std::max(16, roi.ny(geom.voxelSizeMm));
    const int totalNz = std::max(1, roi.nz(geom.voxelSizeMm));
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
    const std::uint64_t filterBytes =
        estimateFilterWorkspaceBytes(geom.detRows, geom.detCols, geom.rebinRows);

    const bool canUseGpu = (profile != HardwareProfile::CpuOnly) && caps.cudaCompiled && !caps.gpus.empty();
    const bool hasRamInfo = (caps.freeRamBytes > 0);
    const std::uint64_t hostReserve = computeHostReserveBytes(caps.freeRamBytes);
    const std::uint64_t usableHostRam =
        (caps.freeRamBytes > hostReserve) ? (caps.freeRamBytes - hostReserve) : 0ULL;

    int computedNz = 1;
    if (canUseGpu) {
        sched.useGpu = true;
        std::vector<GpuDeviceInfo> sorted = caps.gpus;
        std::sort(sorted.begin(), sorted.end(), [](const GpuDeviceInfo &a, const GpuDeviceInfo &b) {
            return a.freeVramBytes > b.freeVramBytes;
        });

        if (profile == HardwareProfile::SafeLowVram || sorted.size() == 1) {
            sched.activeGpuIds.push_back(sorted.front().deviceId);
        } else {
            const std::uint64_t topFree = sorted.front().freeVramBytes;
            for (const auto &g : sorted) {
                if (g.freeVramBytes >= topFree / 2 && g.freeVramBytes > filterBytes + 512ULL * kMiB) {
                    sched.activeGpuIds.push_back(g.deviceId);
                }
            }
            if (sched.activeGpuIds.empty()) {
                sched.activeGpuIds.push_back(sorted.front().deviceId);
            }
        }

        // Size initial slabNz from minimum free VRAM among active GPUs
        std::uint64_t minFreeVram = sorted.front().freeVramBytes;
        for (int id : sched.activeGpuIds) {
            for (const auto &g : caps.gpus) {
                if (g.deviceId == id) minFreeVram = std::min(minFreeVram, g.freeVramBytes);
            }
        }

        double vramFraction = 0.80;
        std::uint64_t minReserve = 1536ULL * kMiB;
        int maxSlabCap = 4096;
        if (profile == HardwareProfile::Balanced) {
            vramFraction = 0.55;
            minReserve = 2048ULL * kMiB;
            maxSlabCap = 2048;
        } else if (profile == HardwareProfile::SafeLowVram) {
            vramFraction = 0.30;
            minReserve = 2200ULL * kMiB;
            maxSlabCap = 512;
        }

        std::uint64_t budget = 0;
        if (minFreeVram > minReserve) {
            budget = std::min(static_cast<std::uint64_t>(static_cast<double>(minFreeVram) * vramFraction),
                              minFreeVram - minReserve);
        }
        // Fused CUDA kernel allocates only ONE d_rec volume buffer (no separate bp_volume)
        std::uint64_t volBudget = (budget > filterBytes) ? (budget - filterBytes) : (256ULL * kMiB);
        computedNz = static_cast<int>(volBudget / std::max<std::uint64_t>(sliceBytes, 1));
        computedNz = std::clamp(roundDownMultiple(computedNz, 16), 1, std::min(maxSlabCap, totalNz));
        if (totalNz >= 16 && computedNz >= 16) {
            computedNz = roundDownMultiple(computedNz, 16);
        }

        if (profile == HardwareProfile::AutoMaximize) {
            sched.ioReaderThreads = std::clamp(cores / 2, 2, 8);
            sched.tiffWriterThreads = std::clamp(cores / 2, 3, 8);
            sched.cpuWorkerThreads = std::max(2, cores - 2);
            sched.prefetchQueueDepth = std::clamp(sched.ioReaderThreads * 4, 8, 32);
        } else if (profile == HardwareProfile::Balanced) {
            sched.ioReaderThreads = std::clamp(cores / 3, 2, 4);
            sched.tiffWriterThreads = std::clamp(cores / 3, 2, 4);
            sched.cpuWorkerThreads = std::max(2, cores / 2);
            sched.prefetchQueueDepth = 12;
        } else {
            sched.ioReaderThreads = 2;
            sched.tiffWriterThreads = 2;
            sched.cpuWorkerThreads = std::max(2, cores / 3);
            sched.prefetchQueueDepth = 6;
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

    // Apply manual thread overrides early (slabNz override handled after host-RAM sizing below)
    if (overrides.overrideReaderThreads) sched.ioReaderThreads = std::clamp(overrides.readerThreads, 1, 16);
    if (overrides.overrideWriterThreads) sched.tiffWriterThreads = std::clamp(overrides.writerThreads, 1, 16);
    if (overrides.overrideCpuThreads) sched.cpuWorkerThreads = std::clamp(overrides.cpuThreads, 1, 64);

    // Clamp prefetch queue depth to host RAM across active workers
    auto clampPrefetchForWorkers = [&](std::uint64_t nWorkers) {
        if (!hasRamInfo || oneFrameBytes == 0) return;
        const std::uint64_t prefetchBudget = usableHostRam / 8ULL;
        const int maxPrefetch = static_cast<int>(prefetchBudget / std::max<std::uint64_t>(1, oneFrameBytes * nWorkers));
        sched.prefetchQueueDepth = std::clamp(sched.prefetchQueueDepth, 2, std::max(2, maxPrefetch));
    };

    // If multi-GPU host staging doesn't even fit 16 slices per GPU, drop to single GPU to preserve slab size
    if (sched.useGpu && hasRamInfo && sched.activeGpuIds.size() > 1) {
        while (sched.activeGpuIds.size() > 1) {
            const std::uint64_t nw = static_cast<std::uint64_t>(sched.activeGpuIds.size());
            const std::uint64_t minMulti = estimateRequiredHostBytes(
                std::min(16, totalNz), 1, true, isFloat32, nw, sliceBytes, writeSliceBytes, oneFrameBytes, 2);
            if (minMulti <= usableHostRam) break;
            sched.activeGpuIds.pop_back();
        }
    }

    const std::uint64_t nWorkers = sched.useGpu ? static_cast<std::uint64_t>(std::max<std::size_t>(1, sched.activeGpuIds.size())) : 1ULL;
    clampPrefetchForWorkers(nWorkers);

    // Enforce true host-RAM cap (accounting for exact bit-depth write buffer, D2H/CPU scratch, and prefetch)
    if (overrides.overrideSlabNz) {
        sched.slabNz = std::clamp(overrides.slabNz, 1, std::max(1, totalNz));
    } else if (hasRamInfo) {
        const int maxFit = findMaxFittingSlabNz(
            computedNz, sched.useGpu, isFloat32, nWorkers, sliceBytes, writeSliceBytes,
            oneFrameBytes, sched.prefetchQueueDepth, usableHostRam);
        if (maxFit <= 0) {
            // Try again with minimum prefetch depth (2)
            sched.prefetchQueueDepth = 2;
            const int minFit = findMaxFittingSlabNz(
                computedNz, sched.useGpu, isFloat32, nWorkers, sliceBytes, writeSliceBytes,
                oneFrameBytes, sched.prefetchQueueDepth, usableHostRam);
            if (minFit <= 0) {
                sched.slabNz = 1;
            } else {
                sched.slabNz = (minFit >= 16 && minFit < totalNz) ? roundDownMultiple(minFit, 16) : minFit;
            }
        } else {
            sched.slabNz = (maxFit >= 16 && maxFit < totalNz) ? roundDownMultiple(maxFit, 16) : maxFit;
        }
    } else {
        sched.slabNz = std::max(1, computedNz);
    }

    // Enforce in-flight reader thread cap so runtime stream workers never exceed the scheduled prefetch window
    if (hasRamInfo) {
        const int maxReadersByWindow = std::max(1, static_cast<int>(nWorkers) * std::max(1, sched.prefetchQueueDepth));
        sched.ioReaderThreads = std::min(sched.ioReaderThreads, maxReadersByWindow);
    }

    // Recompute exact host RAM footprint, double-buffering, projection cache, and OOM check for final slabNz
    const std::uint64_t singleHostReq = estimateRequiredHostBytes(
        sched.slabNz, 1, sched.useGpu, isFloat32, nWorkers, sliceBytes, writeSliceBytes,
        oneFrameBytes, sched.prefetchQueueDepth);
    const std::uint64_t doubleHostReq = estimateRequiredHostBytes(
        sched.slabNz, 2, sched.useGpu, isFloat32, nWorkers, sliceBytes, writeSliceBytes,
        oneFrameBytes, sched.prefetchQueueDepth);

    if (hasRamInfo && singleHostReq > usableHostRam) {
        sched.memoryInsufficient = true;
        sched.asyncDoubleBufferWrite = false;
        sched.batchProjCacheBudgetBytes = 0;
        sched.estimatedHostRamBytes = singleHostReq;
        sched.memoryWarning = QStringLiteral(
            "Insufficient host RAM for %1 slabNz=%2: requires %3 GiB (usable %4 GiB / free %5 GiB). "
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
            const double cacheFrac = (profile == HardwareProfile::AutoMaximize) ? 0.72
                                     : (profile == HardwareProfile::Balanced)   ? 0.48
                                                                                : 0.20;
            sched.batchProjCacheBudgetBytes = std::min<std::uint64_t>(
                static_cast<std::uint64_t>(static_cast<double>(remRam) * cacheFrac),
                48ULL * kGiB);
        } else {
            sched.batchProjCacheBudgetBytes = 0;
        }
        sched.estimatedHostRamBytes = slabHostUsed + sched.batchProjCacheBudgetBytes;
    }

    sched.estimatedVramPerGpuBytes =
        sched.useGpu ? (filterBytes + sliceBytes * static_cast<std::uint64_t>(sched.slabNz)) : 0ULL;

    const QString fmtTag = isFloat32 ? QStringLiteral("32f") : QStringLiteral("16b");
    if (sched.useGpu) {
        QString gpuLabel;
        for (int id : sched.activeGpuIds) {
            for (const auto &g : caps.gpus) {
                if (g.deviceId == id) {
                    if (!gpuLabel.isEmpty()) gpuLabel += QStringLiteral(" + ");
                    gpuLabel += QStringLiteral("GPU%1 %2 (%3/%4 GB)")
                                    .arg(g.deviceId)
                                    .arg(g.name)
                                    .arg(static_cast<double>(g.freeVramBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                    .arg(static_cast<double>(g.totalVramBytes) / static_cast<double>(kGiB), 0, 'f', 1);
                }
            }
        }
        sched.summaryText = QStringLiteral("CUDA [%1] | %2 slabNz=%3 (~%4 GB VRAM, ~%5 GB RAM) | IO=%6R/%7W (%8) | F32 Cache %9 GB | RAM %10/%11 GB")
                                .arg(gpuLabel)
                                .arg(fmtTag)
                                .arg(sched.slabNz)
                                .arg(static_cast<double>(sched.estimatedVramPerGpuBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(static_cast<double>(sched.estimatedHostRamBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(sched.asyncDoubleBufferWrite ? QStringLiteral("2xAsyncW") : QStringLiteral("1xW"))
                                .arg(static_cast<double>(sched.batchProjCacheBudgetBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                .arg(static_cast<double>(caps.freeRamBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                .arg(static_cast<double>(caps.totalRamBytes) / static_cast<double>(kGiB), 0, 'f', 1);
    } else {
        sched.summaryText = QStringLiteral("CPU (%1 threads) | %2 slabNz=%3 (~%4 GB RAM) | IO=%5R/%6W (%7) | RAM %8/%9 GB")
                                .arg(sched.cpuWorkerThreads)
                                .arg(fmtTag)
                                .arg(sched.slabNz)
                                .arg(static_cast<double>(sched.estimatedHostRamBytes) / static_cast<double>(kGiB), 0, 'f', 2)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(sched.asyncDoubleBufferWrite ? QStringLiteral("2xAsyncW") : QStringLiteral("1xW"))
                                .arg(static_cast<double>(caps.freeRamBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                .arg(static_cast<double>(caps.totalRamBytes) / static_cast<double>(kGiB), 0, 'f', 1);
    }
    if (sched.memoryInsufficient) {
        sched.summaryText += QStringLiteral(" | [LOW RAM]");
    }
    return sched;
}

} // namespace ct::helical
