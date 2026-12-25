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
    if (mult <= 1) return val;
    return std::max(mult, (val / mult) * mult);
}

std::uint64_t estimateFilterWorkspaceBytes(int detRows, int detCols, int rebinRows) {
    // d_air + d_p0 + d_p1 + d_diff + d_rebin + d_fftBuf + d_filt + lookup tables + cuFFT plan
    const std::uint64_t det = static_cast<std::uint64_t>(detRows) * static_cast<std::uint64_t>(detCols);
    const std::uint64_t reb = static_cast<std::uint64_t>(rebinRows) * static_cast<std::uint64_t>(detCols);
    int nFft = 1;
    while (nFft < 3 * detCols) nFft <<= 1;
    const std::uint64_t fftBytes =
        static_cast<std::uint64_t>(rebinRows) * static_cast<std::uint64_t>(nFft) * sizeof(float) * 2ULL;
    const std::uint64_t detArrays = det * sizeof(float) * 11ULL;
    const std::uint64_t rebArrays = reb * sizeof(float) * 4ULL;
    // Add 256 MiB headroom for cuFFT workspace and CUDA runtime context
    return detArrays + rebArrays + fftBytes + 256ULL * kMiB;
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
                                         const HardwareOverrides &overrides) {
    HardwareSchedule sched;
    sched.profile = profile;

    const int nx = std::max(16, roi.nx(geom.voxelSizeMm));
    const int ny = std::max(16, roi.ny(geom.voxelSizeMm));
    const int totalNz = std::max(1, roi.nz(geom.voxelSizeMm));
    const int cores = std::max(1, caps.logicalCpuCores);

    const std::uint64_t sliceBytes =
        static_cast<std::uint64_t>(nx) * static_cast<std::uint64_t>(ny) * sizeof(float);
    const std::uint64_t filterBytes =
        estimateFilterWorkspaceBytes(geom.detRows, geom.detCols, geom.rebinRows);

    const bool canUseGpu = (profile != HardwareProfile::CpuOnly) && caps.cudaCompiled && !caps.gpus.empty();

    if (canUseGpu) {
        sched.useGpu = true;
        // Pick GPUs: all GPUs in AutoMaximize/Balanced if multi-GPU, single best GPU in SafeLowVram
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

        // Size slabNz based on minimum free VRAM among active GPUs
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
        // Our fused CUDA kernel only allocates ONE d_rec volume buffer (no separate bp_volume!)
        std::uint64_t volBudget = (budget > filterBytes) ? (budget - filterBytes) : (256ULL * kMiB);
        int computedNz = static_cast<int>(volBudget / std::max<std::uint64_t>(sliceBytes, 1));
        computedNz = std::clamp(roundDownMultiple(computedNz, 16), 16, std::min(maxSlabCap, totalNz));
        if (totalNz < 16) computedNz = totalNz;

        // Smart host-RAM policy: prioritize keeping huge GPU slabNz!
        // Chunked D2H (<= 128 slices float32) converts directly into compact uint16 (half RAM for 16-bit export).
        const std::uint64_t nGpus = static_cast<std::uint64_t>(std::max<std::size_t>(1, sched.activeGpuIds.size()));
        const std::uint64_t hostReserve = 3584ULL * kMiB; // Keep >= 3.5 GiB for Windows + CTStudio UI
        const std::uint64_t chunkScratchBytes = sliceBytes * static_cast<std::uint64_t>(std::min(128, computedNz)) * nGpus;
        const std::uint64_t compactSliceBytes = std::max<std::uint64_t>(1, sliceBytes / 2ULL);

        if (caps.freeRamBytes > hostReserve + chunkScratchBytes + 512ULL * kMiB) {
            const std::uint64_t safeRam = caps.freeRamBytes - hostReserve - chunkScratchBytes;
            // Ensure at least 1 compact write buffer fits without OOM
            const std::uint64_t maxRamForOneSlab = (safeRam * 75ULL) / 100ULL;
            const int ramCapNz = static_cast<int>(maxRamForOneSlab / (compactSliceBytes * nGpus));
            if (ramCapNz >= 16) {
                computedNz = std::min(computedNz, roundDownMultiple(ramCapNz, 16));
            }
        }
        sched.slabNz = std::max(1, computedNz);

        const std::uint64_t oneWriteBufBytes = compactSliceBytes * static_cast<std::uint64_t>(sched.slabNz) * nGpus;
        const std::uint64_t usedScratch = sliceBytes * static_cast<std::uint64_t>(std::min(128, sched.slabNz)) * nGpus;
        const std::uint64_t usableHostRam =
            (caps.freeRamBytes > hostReserve) ? (caps.freeRamBytes - hostReserve) : 0ULL;

        // Enable full double-buffer async TIFF writing whenever 2 write buffers + scratch fit comfortably;
        // otherwise keep the huge GPU slabNz and degrade cleanly to single-buffer write!
        const std::uint64_t doubleNeed = oneWriteBufBytes * 2ULL + usedScratch + 512ULL * kMiB;
        sched.asyncDoubleBufferWrite =
            (profile != HardwareProfile::SafeLowVram) && (usableHostRam >= doubleNeed);

        const std::uint64_t slabHostUsed =
            usedScratch + oneWriteBufBytes * (sched.asyncDoubleBufferWrite ? 2ULL : 1ULL);
        if (usableHostRam > slabHostUsed + 512ULL * kMiB) {
            const std::uint64_t remRam = usableHostRam - slabHostUsed;
            const double cacheFrac = (profile == HardwareProfile::AutoMaximize) ? 0.72
                                     : (profile == HardwareProfile::Balanced)   ? 0.48
                                                                                : 0.20;
            sched.batchProjCacheBudgetBytes = std::min<std::uint64_t>(
                static_cast<std::uint64_t>(static_cast<double>(remRam) * cacheFrac),
                48ULL * kGiB);
        } else {
            sched.batchProjCacheBudgetBytes = 0;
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

        // Clamp prefetch queue depth to host RAM
        const std::uint64_t oneFrameBytes =
            static_cast<std::uint64_t>(geom.detRows) * static_cast<std::uint64_t>(geom.detCols) * sizeof(float);
        if (usableHostRam > 0 && oneFrameBytes > 0) {
            const int maxPrefetch = static_cast<int>((usableHostRam / 8ULL) / oneFrameBytes);
            sched.prefetchQueueDepth = std::clamp(sched.prefetchQueueDepth, 2, std::max(2, maxPrefetch));
        }

        sched.estimatedVramPerGpuBytes = filterBytes + sliceBytes * static_cast<std::uint64_t>(sched.slabNz);
        sched.estimatedHostRamBytes =
            slabHostUsed + sched.batchProjCacheBudgetBytes +
            oneFrameBytes * static_cast<std::uint64_t>(sched.prefetchQueueDepth);
    } else {
        sched.useGpu = false;
        sched.slabNz = std::clamp(std::min(32, totalNz), 1, 32);
        sched.ioReaderThreads = std::clamp(cores / 4, 1, 4);
        sched.tiffWriterThreads = std::clamp(cores / 4, 2, 4);
        sched.cpuWorkerThreads =
            (profile == HardwareProfile::Balanced) ? std::max(1, cores / 2) : std::max(1, cores - 1);
        sched.prefetchQueueDepth = 2;
        sched.estimatedVramPerGpuBytes = 0;
        sched.estimatedHostRamBytes = sliceBytes * static_cast<std::uint64_t>(sched.slabNz) * 2ULL + 512ULL * kMiB;
    }

    // Apply manual overrides
    if (overrides.overrideSlabNz) {
        sched.slabNz = std::clamp(overrides.slabNz, 1, std::max(1, totalNz));
        if (sched.useGpu) {
            sched.estimatedVramPerGpuBytes = filterBytes + sliceBytes * static_cast<std::uint64_t>(sched.slabNz);
        }
    }
    if (overrides.overrideReaderThreads) sched.ioReaderThreads = std::clamp(overrides.readerThreads, 1, 16);
    if (overrides.overrideWriterThreads) sched.tiffWriterThreads = std::clamp(overrides.writerThreads, 1, 16);
    if (overrides.overrideCpuThreads) sched.cpuWorkerThreads = std::clamp(overrides.cpuThreads, 1, 64);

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
        sched.summaryText = QStringLiteral("CUDA [%1] | slabNz=%2 (~%3 GB VRAM) | IO=%4R/%5W (%6) | F32 Cache %7 GB | RAM %8/%9 GB")
                                .arg(gpuLabel)
                                .arg(sched.slabNz)
                                .arg(static_cast<double>(sched.estimatedVramPerGpuBytes) / static_cast<double>(kGiB), 0,
                                     'f', 2)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(sched.asyncDoubleBufferWrite ? QStringLiteral("2xAsyncW") : QStringLiteral("1xW"))
                                .arg(static_cast<double>(sched.batchProjCacheBudgetBytes) / static_cast<double>(kGiB), 0,
                                     'f', 1)
                                .arg(static_cast<double>(caps.freeRamBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                .arg(static_cast<double>(caps.totalRamBytes) / static_cast<double>(kGiB), 0, 'f', 1);
    } else {
        sched.summaryText = QStringLiteral("CPU (%1 threads) | slabNz=%2 | IO=%3R/%4W | RAM %5/%6 GB")
                                .arg(sched.cpuWorkerThreads)
                                .arg(sched.slabNz)
                                .arg(sched.ioReaderThreads)
                                .arg(sched.tiffWriterThreads)
                                .arg(static_cast<double>(caps.freeRamBytes) / static_cast<double>(kGiB), 0, 'f', 1)
                                .arg(static_cast<double>(caps.totalRamBytes) / static_cast<double>(kGiB), 0, 'f', 1);
    }
    return sched;
}

} // namespace ct::helical
