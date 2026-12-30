#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalProjectionCache.h"
#include "processing/helical/HelicalScheduler.h"

#ifdef CT_HELICAL_CUDA
#include "processing/helical/HelicalCuda.h"
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <chrono>
#include <cmath>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace ct::helical;

TEST(HelicalReconTest, LookupTablesClampRevFracAndGeometricCor) {
    HelicalGeometryParams p;
    p.detRows = 256;
    p.detCols = 256;
    p.pixelSizeMm = 0.5;
    p.sodMm = 200.0;
    p.sddMm = 600.0;
    p.pitchMmPerTurn = 40.0;
    p.projsPerTurn = 360;
    p.uCorPx = 123.25;
    p.rebinRows = 128;

    HelicalRoiBox roi;
    roi.xMinMm = -20.0;
    roi.xMaxMm = 20.0;
    roi.yMinMm = -20.0;
    roi.yMaxMm = 20.0;

    const KatsevichTables t = buildKatsevichTables(p, roi);
    ASSERT_EQ(t.revFrac0.size(), static_cast<std::size_t>(256 * 256));
    for (float f : t.revFrac0) {
        ASSERT_GE(f, 0.0f);
        ASSERT_LE(f, 1.0f);
    }
    EXPECT_NEAR(t.uCorPx, 123.25, 1e-6);
}

TEST(HelicalReconTest, HardwareSchedulerAdaptsToProfiles) {
    HardwareCaps caps;
    caps.cudaCompiled = true;
    caps.logicalCpuCores = 16;
    caps.totalRamBytes = 32ULL * 1024 * 1024 * 1024;
    caps.freeRamBytes = 16ULL * 1024 * 1024 * 1024;
    GpuDeviceInfo gpu;
    gpu.deviceId = 0;
    gpu.name = QStringLiteral("Test GPU");
    gpu.totalVramBytes = 8ULL * 1024 * 1024 * 1024;
    gpu.freeVramBytes = 7ULL * 1024 * 1024 * 1024;
    caps.gpus.push_back(gpu);

    HelicalGeometryParams geom;
    HelicalRoiBox roi;
    roi.xMinMm = -34.0;
    roi.xMaxMm = 34.0;
    roi.yMinMm = -34.0;
    roi.yMaxMm = 34.0;
    roi.zMinMm = -100.0;
    roi.zMaxMm = 100.0;

    const HardwareSchedule sMax = computeHardwareSchedule(caps, geom, roi, HardwareProfile::AutoMaximize);
    const HardwareSchedule sBal = computeHardwareSchedule(caps, geom, roi, HardwareProfile::Balanced);
    const HardwareSchedule sSafe = computeHardwareSchedule(caps, geom, roi, HardwareProfile::SafeLowVram);
    const HardwareSchedule sCpu = computeHardwareSchedule(caps, geom, roi, HardwareProfile::CpuOnly);

    EXPECT_TRUE(sMax.useGpu);
    EXPECT_GE(sMax.slabNz, sBal.slabNz);
    EXPECT_GE(sBal.slabNz, sSafe.slabNz);
    EXPECT_FALSE(sCpu.useGpu);
    EXPECT_GT(sCpu.cpuWorkerThreads, 1);

    // Verify 32 GB GPU unlocks huge slabs (> 1200 layers, ~22-25 GB VRAM) with adaptive double-buffer
    HardwareCaps caps32;
    caps32.cudaCompiled = true;
    caps32.logicalCpuCores = 24;
    caps32.totalRamBytes = 128ULL * 1024 * 1024 * 1024;
    caps32.freeRamBytes = 96ULL * 1024 * 1024 * 1024;
    GpuDeviceInfo gpu32;
    gpu32.deviceId = 0;
    gpu32.name = QStringLiteral("32GB Workstation GPU");
    gpu32.totalVramBytes = 32ULL * 1024 * 1024 * 1024;
    gpu32.freeVramBytes = 30ULL * 1024 * 1024 * 1024;
    caps32.gpus.push_back(gpu32);

    HelicalRoiBox fullRoi{-34.0, 34.0, -34.0, 34.0, -188.0, 189.0};
    const HardwareSchedule s32 = computeHardwareSchedule(caps32, geom, fullRoi, HardwareProfile::AutoMaximize);
    EXPECT_GE(s32.slabNz, 1200) << "32GB GPU should not be capped at 384! Got: " << s32.summaryText.toStdString();
    EXPECT_TRUE(s32.asyncDoubleBufferWrite);
    EXPECT_GT(s32.batchProjCacheBudgetBytes, 8ULL * 1024 * 1024 * 1024);

    // Verify 32 GB GPU paired with tighter 32 GB host RAM keeps huge GPU slab by degrading to single-buffer cleanly
    caps32.totalRamBytes = 32ULL * 1024 * 1024 * 1024;
    caps32.freeRamBytes = 20ULL * 1024 * 1024 * 1024;
    const HardwareSchedule s32Tight = computeHardwareSchedule(caps32, geom, fullRoi, HardwareProfile::AutoMaximize);
    EXPECT_GE(s32Tight.slabNz, 1000) << "Tight RAM should still preserve huge GPU slab: " << s32Tight.summaryText.toStdString();
    EXPECT_FALSE(s32Tight.asyncDoubleBufferWrite);
}

#ifdef CT_HELICAL_CUDA
TEST(HelicalReconTest, CudaVsCpuFilterAndBackprojectParity) {
    const auto gpus = cuda::probeCudaDevices();
    if (gpus.empty()) GTEST_SKIP() << "No CUDA GPU available";

    HelicalGeometryParams p;
    p.detRows = 128;
    p.detCols = 128;
    p.pixelSizeMm = 1.0;
    p.sodMm = 200.0;
    p.sddMm = 600.0;
    p.voxelSizeMm = p.pixelSizeMm / (p.sddMm / p.sodMm);
    p.pitchMmPerTurn = 40.0;
    p.projsPerTurn = 180;
    p.totalFrames = 180;
    p.uCorPx = 62.35; // Fractional COR to test exact geometric parity
    p.rebinRows = 64;
    p.tdSmooth = 0.025;
    p.perViewAirDriftNorm = true;
    p.airBorderWidthPx = 8;

    HelicalRoiBox roi{-15.0, 15.0, -15.0, 15.0, -5.0, 5.0};
    const KatsevichTables tables = buildKatsevichTables(p, roi);

    const int nPix = p.detRows * p.detCols;
    std::vector<float> air(static_cast<std::size_t>(nPix), 16000.0f);
    std::vector<float> raw0(static_cast<std::size_t>(nPix), 16000.0f);
    std::vector<float> raw1(static_cast<std::size_t>(nPix), 16000.0f);

    // Synthetic smooth cylinder-like attenuation in two adjacent projections
    for (int r = 0; r < p.detRows; ++r) {
        for (int c = 0; c < p.detCols; ++c) {
            const float dx0 = static_cast<float>(c) - 64.0f;
            const float dx1 = static_cast<float>(c) - 64.4f;
            const float att0 = 0.6f * std::exp(-(dx0 * dx0) / 180.0f);
            const float att1 = 0.6f * std::exp(-(dx1 * dx1) / 180.0f);
            raw0[static_cast<std::size_t>(r) * p.detCols + c] = 16000.0f * std::exp(-att0);
            raw1[static_cast<std::size_t>(r) * p.detCols + c] = 16000.0f * std::exp(-att1);
        }
    }

    // 1. Compare filtered projection CPU vs CUDA
    std::vector<float> p0Cpu, p1Cpu, filtCpu;
    preprocessProjectionCpu(raw0.data(), air.data(), p, &p0Cpu);
    preprocessProjectionCpu(raw1.data(), air.data(), p, &p1Cpu);
    filterPairKatsevichCpu(p0Cpu.data(), p1Cpu.data(), p, tables, 4, &filtCpu);

    cuda::HelicalCudaSession sess;
    cuda::CudaHelicalConfig cfg;
    cfg.detRows = tables.detRows;
    cfg.detCols = tables.detCols;
    cfg.rebinRows = tables.rebinRows;
    cfg.nFft = tables.nFft;
    cfg.sodMm = p.sodMm;
    cfg.sddMm = p.sddMm;
    cfg.pixelSizeMm = p.pixelSizeMm;
    cfg.deltaS = tables.deltaS;
    cfg.projsPerTurn = p.projsPerTurn;
    cfg.verticalFlip = p.verticalFlip;
    cfg.horizontalFlip = false;
    cfg.perViewAirDriftNorm = p.perViewAirDriftNorm;
    cfg.airBorderWidthPx = p.airBorderWidthPx;
    cuda::CudaKatsevichTables ct;
    ct.fwdIdx = tables.fwdIdx.data();
    ct.fwdFrac = tables.fwdFrac.data();
    ct.revIdx0 = tables.revIdx0.data();
    ct.revFrac0 = tables.revFrac0.data();
    ct.tdMask = tables.tdMask.data();
    ct.coeffCol = tables.coeffCol.data();
    ct.coeffRow = tables.coeffRow.data();
    ct.lenCorr = tables.lenCorr.data();
    ct.hilbertKernel = tables.hilbertKernel.data();
    ct.hilbertKernelLen = static_cast<int>(tables.hilbertKernel.size());

    std::string err;
    const int nx = 48, ny = 48, nz = 4;
    ASSERT_TRUE(sess.initialize(gpus.front().deviceId, cfg, ct, air.data(), nx, ny, nz, &err)) << err;

    std::vector<float> filtGpu;
    ASSERT_TRUE(sess.debugFilterPair(raw0.data(), raw1.data(), &filtGpu, &err)) << err;
    ASSERT_EQ(filtCpu.size(), filtGpu.size());

    double maxDiff = 0.0, sumSq = 0.0;
    for (std::size_t i = 0; i < filtCpu.size(); ++i) {
        const double d = std::abs(static_cast<double>(filtCpu[i]) - static_cast<double>(filtGpu[i]));
        maxDiff = std::max(maxDiff, d);
        sumSq += d * d;
    }
    const double rmse = std::sqrt(sumSq / static_cast<double>(filtCpu.size()));
    EXPECT_LT(rmse, 1e-3) << "Filter CPU vs CUDA RMSE too high (maxDiff=" << maxDiff << ")";

    // 2. Compare fused backprojection CPU vs CUDA
    std::vector<float> volCpu(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    std::vector<float> volGpu(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    backprojectViewCpu(filtCpu.data(), p, 0.35, 1.2, -12.0, -12.0, -2.0, 0.5, nx, ny, nz, tables.uCorPx, 4, volCpu.data());

    sess.resetVolume();
    ASSERT_TRUE(sess.uploadAndPreprocess(raw0.data(), 0, &err));
    ASSERT_TRUE(sess.uploadAndPreprocess(raw1.data(), 1, &err));
    ASSERT_TRUE(sess.filterAndBackprojectSlab(0, 1, 0.35, 1.2, -12.0, -12.0, -2.0, 0.5, tables.uCorPx, &err));
    ASSERT_TRUE(sess.downloadVolume(volGpu.data(), nz, &err));

    double bpSumSq = 0.0;
    for (std::size_t i = 0; i < volCpu.size(); ++i) {
        const double d = static_cast<double>(volCpu[i]) - static_cast<double>(volGpu[i]);
        bpSumSq += d * d;
    }
    const double bpRmse = std::sqrt(bpSumSq / static_cast<double>(volCpu.size()));
    EXPECT_LT(bpRmse, 1e-4) << "Backprojection CPU vs CUDA RMSE too high";
}
#endif

TEST(HelicalReconTest, TiffSaveRoundTripU16AndF32) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const int w = 64, h = 48;
    std::vector<float> pix(static_cast<std::size_t>(w) * h);
    for (int i = 0; i < w * h; ++i) pix[static_cast<std::size_t>(i)] = 0.03f * static_cast<float>(i) / (w * h);

    QString err;
    const QString p16 = tmp.filePath(QStringLiteral("test_u16.tiff"));
    const QString p32 = tmp.filePath(QStringLiteral("test_f32.tiff"));
    ASSERT_TRUE(saveSliceTiffUInt16(p16, pix.data(), w, h, 0.0f, 0.045f, 0.03645, &err)) << err.toStdString();
    ASSERT_TRUE(saveSliceTiffFloat32(p32, pix.data(), w, h, 0.03645, &err)) << err.toStdString();
    EXPECT_GT(QFileInfo(p16).size(), w * h * 2);
    EXPECT_GT(QFileInfo(p32).size(), w * h * 4);
    EXPECT_TRUE(validateExistingSliceTiff(p16, w, h, OutputBitDepth::UInt16));
    EXPECT_FALSE(validateExistingSliceTiff(p16, w, h, OutputBitDepth::Float32));
    EXPECT_TRUE(validateExistingSliceTiff(p32, w, h, OutputBitDepth::Float32));
    EXPECT_FALSE(validateExistingSliceTiff(p32, w, h, OutputBitDepth::UInt16));

    // 1-byte truncation regression (exact reviewer repro: 64x48 Float32 12422B -> 12421B, plus UInt16)
    auto makeTruncatedCopy = [&](const QString &srcPath, const QString &dstName, qint64 trimBytes) {
        QFile sf(srcPath);
        EXPECT_TRUE(sf.open(QIODevice::ReadOnly));
        QByteArray data = sf.readAll();
        data.chop(static_cast<int>(trimBytes));
        const QString dst = tmp.filePath(dstName);
        QFile df(dst);
        EXPECT_TRUE(df.open(QIODevice::WriteOnly));
        df.write(data);
        return dst;
    };
    const QString p32Trunc1 = makeTruncatedCopy(p32, QStringLiteral("trunc1_f32.tiff"), 1);
    const QString p16Trunc1 = makeTruncatedCopy(p16, QStringLiteral("trunc1_u16.tiff"), 1);
    EXPECT_FALSE(validateExistingSliceTiff(p32Trunc1, w, h, OutputBitDepth::Float32));
    EXPECT_FALSE(validateExistingSliceTiff(p16Trunc1, w, h, OutputBitDepth::UInt16));

    // Illegal StripOffsets / StripByteCounts regressions in Float32 TIFF IFD
    auto patchTagU32 = [&](const QString &srcPath, const QString &dstName, std::uint16_t targetTag, std::uint32_t newVal) {
        QFile sf(srcPath);
        EXPECT_TRUE(sf.open(QIODevice::ReadOnly));
        QByteArray data = sf.readAll();
        const std::uint16_t numTags = static_cast<std::uint8_t>(data[8]) | (static_cast<std::uint16_t>(static_cast<std::uint8_t>(data[9])) << 8);
        bool patched = false;
        for (std::uint16_t i = 0; i < numTags; ++i) {
            const int off = 10 + static_cast<int>(i) * 12;
            const std::uint16_t tag = static_cast<std::uint8_t>(data[off]) | (static_cast<std::uint16_t>(static_cast<std::uint8_t>(data[off + 1])) << 8);
            if (tag == targetTag) {
                data[off + 8] = static_cast<char>(newVal & 0xFFu);
                data[off + 9] = static_cast<char>((newVal >> 8) & 0xFFu);
                data[off + 10] = static_cast<char>((newVal >> 16) & 0xFFu);
                data[off + 11] = static_cast<char>((newVal >> 24) & 0xFFu);
                patched = true;
                break;
            }
        }
        EXPECT_TRUE(patched);
        const QString dst = tmp.filePath(dstName);
        QFile df(dst);
        EXPECT_TRUE(df.open(QIODevice::WriteOnly));
        df.write(data);
        return dst;
    };
    EXPECT_FALSE(validateExistingSliceTiff(patchTagU32(p32, QStringLiteral("bad_off_hdr.tiff"), 273, 4), w, h, OutputBitDepth::Float32));
    EXPECT_FALSE(validateExistingSliceTiff(patchTagU32(p32, QStringLiteral("bad_off_ifd.tiff"), 273, 12), w, h, OutputBitDepth::Float32));
    EXPECT_FALSE(validateExistingSliceTiff(patchTagU32(p32, QStringLiteral("bad_off_eof.tiff"), 273, 135), w, h, OutputBitDepth::Float32));
    EXPECT_FALSE(validateExistingSliceTiff(patchTagU32(p32, QStringLiteral("bad_cnt.tiff"), 279, static_cast<std::uint32_t>(w * h * 4 - 1)), w, h, OutputBitDepth::Float32));
}

TEST(HelicalReconTest, SchedulerFloat32AndLowMemoryBudgets) {
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr std::uint64_t kGiB = 1024ULL * kMiB;

    HardwareCaps caps32;
    caps32.cudaCompiled = true;
    caps32.logicalCpuCores = 24;
    caps32.totalRamBytes = 32ULL * kGiB;
    caps32.freeRamBytes = 20ULL * kGiB;
    GpuDeviceInfo gpu32;
    gpu32.deviceId = 0;
    gpu32.name = QStringLiteral("32GB GPU");
    gpu32.totalVramBytes = 32ULL * kGiB;
    gpu32.freeVramBytes = 30ULL * kGiB;
    caps32.gpus.push_back(gpu32);

    HelicalGeometryParams geom;
    HelicalRoiBox fullRoi{-34.0, 34.0, -34.0, 34.0, -188.0, 189.0};
    const std::uint64_t nx = static_cast<std::uint64_t>(fullRoi.nx(geom.voxelSizeMm));
    const std::uint64_t ny = static_cast<std::uint64_t>(fullRoi.ny(geom.voxelSizeMm));
    const std::uint64_t f32SliceBytes = nx * ny * sizeof(float);
    const std::uint64_t u16SliceBytes = nx * ny * sizeof(std::uint16_t);

    // 32 GiB GPU / 20 GiB free RAM: Float32 export must account for full 4 B/voxel write buffer!
    const HardwareSchedule sU16 = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::UInt16);
    const HardwareSchedule sF32 = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::Float32);
    EXPECT_FALSE(sU16.memoryInsufficient);
    EXPECT_FALSE(sF32.memoryInsufficient);
    EXPECT_LT(sF32.slabNz, sU16.slabNz);
    EXPECT_LE(static_cast<std::uint64_t>(sF32.slabNz) * f32SliceBytes, sF32.estimatedHostRamBytes);
    EXPECT_LT(sF32.estimatedHostRamBytes, caps32.freeRamBytes);
    EXPECT_FALSE(sF32.asyncDoubleBufferWrite);

    // Low host RAM (2 GiB free) with 32 GiB GPU: must shrink slabNz safely instead of keeping 1792 layers!
    caps32.totalRamBytes = 8ULL * kGiB;
    caps32.freeRamBytes = 2ULL * kGiB;
    const HardwareSchedule sLowU16 = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::UInt16);
    const HardwareSchedule sLowF32 = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::Float32);
    EXPECT_FALSE(sLowU16.memoryInsufficient);
    EXPECT_FALSE(sLowF32.memoryInsufficient);
    EXPECT_LT(sLowU16.slabNz, 200);
    EXPECT_LT(sLowF32.slabNz, 200);
    EXPECT_LT(static_cast<std::uint64_t>(sLowU16.slabNz) * u16SliceBytes, caps32.freeRamBytes);
    EXPECT_LT(static_cast<std::uint64_t>(sLowF32.slabNz) * f32SliceBytes, caps32.freeRamBytes);
    EXPECT_LT(sLowU16.estimatedHostRamBytes, caps32.freeRamBytes);
    EXPECT_LT(sLowF32.estimatedHostRamBytes, caps32.freeRamBytes);
    EXPECT_FALSE(sLowU16.asyncDoubleBufferWrite);
    EXPECT_FALSE(sLowF32.asyncDoubleBufferWrite);

    // Ultra-low host RAM (64 MiB free): cannot even fit 1 slice + minimal prefetch -> explicit memoryInsufficient!
    caps32.freeRamBytes = 64ULL * kMiB;
    const HardwareSchedule sOom = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::Float32);
    EXPECT_TRUE(sOom.memoryInsufficient);
    EXPECT_FALSE(sOom.memoryWarning.isEmpty());
    EXPECT_EQ(sOom.batchProjCacheBudgetBytes, 0ULL);

    // Oversized manual slabNz override under 2 GiB free RAM must report memoryInsufficient honestly
    caps32.freeRamBytes = 2ULL * kGiB;
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2000;
    const HardwareSchedule sManualOom = computeHardwareSchedule(
        caps32, geom, fullRoi, HardwareProfile::AutoMaximize, ov, OutputBitDepth::Float32);
    EXPECT_TRUE(sManualOom.memoryInsufficient);
    EXPECT_GE(sManualOom.estimatedHostRamBytes, 2000ULL * f32SliceBytes);
}

namespace {

DatasetScanInfo createSyntheticRawHelicalDataset(const QDir &dir,
                                                 int detRows,
                                                 int detCols,
                                                 int totalFrames,
                                                 int projsPerTurn,
                                                 double turns,
                                                 float bodyIntensity,
                                                 float airIntensity) {
    DatasetScanInfo info;
    info.valid = true;
    info.directory = dir.absolutePath();
    info.format = ProjectionFormat::RawBinary;
    info.metadataSourceSummary = QStringLiteral("Synthetic RawBinary");

    std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, bodyIntensity);
    std::vector<float> airFrame(static_cast<std::size_t>(detRows) * detCols, airIntensity);
    // Put a small dense cylinder shadow in the center of body frames
    for (int r = detRows / 4; r < (3 * detRows) / 4; ++r) {
        for (int c = detCols / 2 - 2; c <= detCols / 2 + 2; ++c) {
            if (c >= 0 && c < detCols) {
                frame[static_cast<std::size_t>(r) * detCols + c] = bodyIntensity * 0.65f;
            }
        }
    }

    for (int k = 0; k < totalFrames; ++k) {
        const QString p = dir.filePath(QStringLiteral("proj_%1.raw").arg(k, 4, 10, QLatin1Char('0')));
        QFile f(p);
        EXPECT_TRUE(f.open(QIODevice::WriteOnly));
        const auto &src = (k >= totalFrames - 5) ? airFrame : frame;
        f.write(reinterpret_cast<const char *>(src.data()),
                static_cast<qint64>(src.size() * sizeof(float)));
        f.close();
        info.framePaths.push_back(p);
    }

    HelicalGeometryParams p;
    p.detRows = detRows;
    p.detCols = detCols;
    p.pixelSizeMm = 1.0;
    p.voxelSizeMm = 2.0;
    p.sodMm = 100.0;
    p.sddMm = 200.0;
    p.pitchMmPerTurn = 12.0;
    p.turns = turns;
    p.projsPerTurn = projsPerTurn;
    p.totalFrames = totalFrames;
    p.uCorPx = 0.5 * static_cast<double>(detCols - 1);
    p.rebinRows = 32;
    p.rawHeaderBytes = 0;
    p.rawBigEndian = false;
    p.airMode = AirFieldMode::FixedScalar;
    p.airFixedValue = static_cast<double>(airIntensity);
    p.airFrameStart = std::max(0, totalFrames - 2);
    p.airFrameEnd = totalFrames - 1;
    p.perViewAirDriftNorm = false;
    info.detectedParams = p;
    info.suggestedRoi = HelicalRoiBox{-8.0, 8.0, -8.0, 8.0, -4.0, 4.0};
    return info;
}

} // namespace

TEST(HelicalReconTest, AirFieldCacheInvalidationAndDimensionGuard) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const DatasetScanInfo info = createSyntheticRawHelicalDataset(QDir(tmp.path()), 24, 32, 16, 16, 1.0, 8000.0f, 20000.0f);
    HelicalGeometryParams params = info.detectedParams;
    params.airMode = AirFieldMode::AutoPureAirPlane;

    AirFieldCache cache;
    QString err;
    bool recomputed = false;

    // Initial auto air estimation
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    ASSERT_EQ(cache.pixels.size(), static_cast<std::size_t>(24 * 32));
    EXPECT_NEAR(cache.pixels[0], 20000.0f, 200.0f);

    // Identical settings hit cache without recomputing
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_FALSE(recomputed);

    // Switching to FixedScalar invalidates cache and reflects new I0 immediately
    params.airMode = AirFieldMode::FixedScalar;
    params.airFixedValue = 12345.0;
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    EXPECT_FLOAT_EQ(cache.pixels[0], 12345.0f);

    // Changing fixed I0 value invalidates cache
    params.airFixedValue = 9876.0;
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    EXPECT_FLOAT_EQ(cache.pixels[0], 9876.0f);

    // Switching to CustomFrameRange invalidates cache and samples requested frames (~8000)
    params.airMode = AirFieldMode::CustomFrameRange;
    params.airFrameStart = 0;
    params.airFrameEnd = 2;
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    EXPECT_LT(cache.pixels[0], 9000.0f);
    EXPECT_GT(cache.pixels[0], 7000.0f);

    // Switching to ExternalFile invalidates cache
    const QString extPath = tmp.filePath(QStringLiteral("ext_air.tiff"));
    std::vector<float> extPix(24 * 32, 15000.0f);
    ASSERT_TRUE(saveSliceTiffFloat32(extPath, extPix.data(), 32, 24, 1.0, &err)) << err.toStdString();
    params.airMode = AirFieldMode::ExternalFile;
    params.airExternalPath = extPath;
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    EXPECT_NEAR(cache.pixels[0], 15000.0f, 10.0f);

    // Changing detector dimensions invalidates cache and resizes air field
    params.airMode = AirFieldMode::FixedScalar;
    params.airFixedValue = 16000.0;
    params.detRows = 16;
    params.detCols = 12;
    ASSERT_TRUE(ensureAirField(info, params, &cache, &err, &recomputed)) << err.toStdString();
    EXPECT_TRUE(recomputed);
    EXPECT_EQ(cache.pixels.size(), static_cast<std::size_t>(16 * 12));

    // Entry-point dimension guard: passing mismatched airField size must fail cleanly everywhere
    std::vector<float> wrongAir(24 * 32, 16000.0f);
    const OrthogonalScoutResult sc = buildOrthogonalHelicalScouts(info, params, wrongAir);
    EXPECT_FALSE(sc.ok);
    EXPECT_TRUE(sc.errorText.contains(QStringLiteral("mismatch"), Qt::CaseInsensitive));

    const ReconSliceResult sl = reconstructSingleSlice(info, params, info.suggestedRoi, wrongAir, 0.0, HardwareProfile::CpuOnly);
    EXPECT_FALSE(sl.ok);
    EXPECT_TRUE(sl.errorText.contains(QStringLiteral("mismatch"), Qt::CaseInsensitive));

    const CorSearchResult cr = calibrateCorTwoStage(info, params, info.suggestedRoi, wrongAir, CorSearchOptions{}, HardwareProfile::CpuOnly);
    EXPECT_FALSE(cr.ok);
    EXPECT_TRUE(cr.errorText.contains(QStringLiteral("mismatch"), Qt::CaseInsensitive));

    HelicalExportOptions expOpts;
    expOpts.outputDir = tmp.filePath(QStringLiteral("out_mismatch"));
    const ReconBatchResult br = reconstructVolumeBatch(info, params, info.suggestedRoi, wrongAir, expOpts, HardwareProfile::CpuOnly);
    EXPECT_FALSE(br.ok);
    EXPECT_TRUE(br.errorText.contains(QStringLiteral("mismatch"), Qt::CaseInsensitive));
}

TEST(HelicalReconTest, BatchResumeRejectsParameterMismatchAndCorruptSlices) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString dataDirPath = tmp.filePath(QStringLiteral("raw_data"));
    ASSERT_TRUE(QDir().mkpath(dataDirPath));
    const DatasetScanInfo info = createSyntheticRawHelicalDataset(QDir(dataDirPath), 24, 32, 32, 32, 1.0, 12000.0f, 20000.0f);

    HelicalGeometryParams params = info.detectedParams;
    const HelicalRoiBox roi = info.suggestedRoi; // 8x8x4 slices
    std::vector<float> air(static_cast<std::size_t>(params.detRows) * params.detCols, 20000.0f);

    HelicalExportOptions expOpts;
    expOpts.outputDir = tmp.filePath(QStringLiteral("recon_out"));
    expOpts.bitDepth = OutputBitDepth::UInt16;
    expOpts.autoEstimateWindow = false;
    expOpts.floatMin = 0.0f;
    expOpts.floatMax = 0.05f;
    expOpts.skipExistingSlabs = true;
    expOpts.writeMetadataJson = true;

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2; // 2 slabs of 2 slices each

    const ReconBatchResult first = reconstructVolumeBatch(info, params, roi, air, expOpts, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(first.ok) << first.errorText.toStdString();
    EXPECT_EQ(first.slicesWritten, 4);
    EXPECT_EQ(first.slicesSkipped, 0);

    const QString metaPath = QDir(expOpts.outputDir).filePath(QStringLiteral("recon_metadata.json"));
    QFile mf(metaPath);
    ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
    const QByteArray originalMeta = mf.readAll();
    mf.close();
    ASSERT_FALSE(originalMeta.isEmpty());

    auto assertMetaUnchanged = [&]() {
        QFile check(metaPath);
        ASSERT_TRUE(check.open(QIODevice::ReadOnly));
        EXPECT_EQ(check.readAll(), originalMeta);
    };

    // 1. COR change must reject resume AND leave recon_metadata.json untouched
    {
        HelicalGeometryParams pCor = params;
        pCor.uCorPx += 1.25;
        const ReconBatchResult r = reconstructVolumeBatch(info, pCor, roi, air, expOpts, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(r.ok);
        EXPECT_TRUE(r.errorText.contains(QStringLiteral("Resume rejected"), Qt::CaseInsensitive));
        assertMetaUnchanged();
    }

    // 2. Output bit-depth change must reject resume AND leave recon_metadata.json untouched
    {
        HelicalExportOptions eF32 = expOpts;
        eF32.bitDepth = OutputBitDepth::Float32;
        const ReconBatchResult r = reconstructVolumeBatch(info, params, roi, air, eF32, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(r.ok);
        assertMetaUnchanged();
    }

    // 3. Manual mapping window change must reject resume AND leave recon_metadata.json untouched
    {
        HelicalExportOptions eWin = expOpts;
        eWin.floatMax = 0.08f;
        const ReconBatchResult r = reconstructVolumeBatch(info, params, roi, air, eWin, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(r.ok);
        assertMetaUnchanged();
    }

    // 4. Air field change must reject resume AND leave recon_metadata.json untouched
    {
        std::vector<float> air2(static_cast<std::size_t>(params.detRows) * params.detCols, 18000.0f);
        HelicalGeometryParams pAir = params;
        pAir.airFixedValue = 18000.0;
        const ReconBatchResult r = reconstructVolumeBatch(info, pAir, roi, air2, expOpts, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(r.ok);
        assertMetaUnchanged();
    }

    // 5. Same job with a 1-byte truncated slice in slab 1: slab 0 skips, slab 1 re-reconstructs and heals!
    const QString corruptPath = QDir(expOpts.outputDir).filePath(QStringLiteral("slice_00002.tiff"));
    {
        QFile cf(corruptPath);
        ASSERT_TRUE(cf.open(QIODevice::ReadOnly));
        QByteArray bytes = cf.readAll();
        cf.close();
        ASSERT_GT(bytes.size(), 16);
        bytes.chop(1); // Truncate by only 1 byte!
        ASSERT_TRUE(cf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        cf.write(bytes);
        cf.close();
    }
    EXPECT_FALSE(validateExistingSliceTiff(corruptPath, roi.nx(params.voxelSizeMm), roi.ny(params.voxelSizeMm), OutputBitDepth::UInt16));

    const ReconBatchResult resumed = reconstructVolumeBatch(info, params, roi, air, expOpts, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resumed.ok) << resumed.errorText.toStdString();
    EXPECT_EQ(resumed.slicesSkipped, 2);
    EXPECT_EQ(resumed.slicesWritten, 2);
    EXPECT_TRUE(validateExistingSliceTiff(corruptPath, roi.nx(params.voxelSizeMm), roi.ny(params.voxelSizeMm), OutputBitDepth::UInt16));

    // 6. Orphan slices without recon_metadata.json must reject resume
    ASSERT_TRUE(QFile::remove(metaPath));
    const ReconBatchResult noMeta = reconstructVolumeBatch(info, params, roi, air, expOpts, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(noMeta.ok);
    EXPECT_TRUE(noMeta.errorText.contains(QStringLiteral("recon_metadata.json"), Qt::CaseInsensitive));
}

TEST(HelicalReconTest, OfflineOverwriteCancelWriteFailureNoMetadataAndSwapLedger) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString dataDirPath = tmp.filePath(QStringLiteral("raw_hel_ledger"));
    const QString outDirD = tmp.filePath(QStringLiteral("out_D"));
    const QString outDirBRef = tmp.filePath(QStringLiteral("out_B_ref"));
    const QString outDirWF = tmp.filePath(QStringLiteral("out_wf"));
    const QString outDirNoMeta = tmp.filePath(QStringLiteral("out_nometa"));
    ASSERT_TRUE(QDir().mkpath(dataDirPath));

    auto readAll = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto slicePath = [](const QString &dir, int idx) {
        return QDir(dir).filePath(QStringLiteral("slice_%1.tiff").arg(idx, 5, 10, QLatin1Char('0')));
    };

    // Dataset A (objectVal=10000) vs Dataset B (same filenames, objectVal=15000 -> ~0.5x attenuation)
    const DatasetScanInfo infoA = createSyntheticRawHelicalDataset(QDir(dataDirPath), 24, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
    ASSERT_TRUE(infoA.valid);

    HelicalGeometryParams params = infoA.detectedParams;
    const HelicalRoiBox roi = infoA.suggestedRoi; // 4 slices
    std::vector<float> air(static_cast<std::size_t>(params.detRows) * params.detCols, 20000.0f);
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2; // 2 slabs x 2 slices

    HelicalExportOptions expA;
    expA.outputDir = outDirD;
    expA.bitDepth = OutputBitDepth::UInt16;
    expA.autoEstimateWindow = false;
    expA.floatMin = 0.0f;
    expA.floatMax = 0.05f;
    expA.skipExistingSlabs = true;
    expA.writeMetadataJson = true;

    // 1) Complete A in D
    const auto resA = reconstructVolumeBatch(infoA, params, roi, air, expA, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resA.ok) << resA.errorText.toStdString();
    ASSERT_EQ(resA.slicesWritten, 4);
    const QByteArray sliceA2 = readAll(slicePath(outDirD, 2));
    ASSERT_FALSE(sliceA2.isEmpty());

    // Overwrite same filenames with B and build clean B reference
    const DatasetScanInfo infoB = createSyntheticRawHelicalDataset(QDir(dataDirPath), 24, 32, 32, 32, 1.0, 15000.0f, 20000.0f);
    ASSERT_TRUE(infoB.valid);
    HelicalExportOptions expBRef = expA;
    expBRef.outputDir = outDirBRef;
    expBRef.skipExistingSlabs = false;
    const auto resBRef = reconstructVolumeBatch(infoB, params, roi, air, expBRef, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resBRef.ok) << resBRef.errorText.toStdString();
    std::vector<QByteArray> refB(4);
    for (int z = 0; z < 4; ++z) {
        refB[static_cast<std::size_t>(z)] = readAll(slicePath(outDirBRef, z));
        ASSERT_FALSE(refB[static_cast<std::size_t>(z)].isEmpty());
    }
    ASSERT_NE(refB[2], sliceA2);

    // 2) Overwrite B into D with skipExistingSlabs=false, cancel at completedSlabs==1 -> resume MUST NOT skip old A slab 1!
    HelicalExportOptions expBOver = expA;
    expBOver.skipExistingSlabs = false;
    std::atomic<bool> cancelAt1{false};
    const auto resCancel = reconstructVolumeBatch(
        infoB, params, roi, air, expBOver, HardwareProfile::CpuOnly, ov, &cancelAt1,
        [&](const ReconProgress &pr) {
            if (pr.completedSlabs >= 1) cancelAt1.store(true);
        });
    EXPECT_FALSE(resCancel.ok);
    EXPECT_TRUE(resCancel.canceled);
    EXPECT_EQ(resCancel.slicesWritten, 2);
    EXPECT_EQ(readAll(slicePath(outDirD, 2)), sliceA2);

    HelicalExportOptions expBRes = expA;
    expBRes.skipExistingSlabs = true;
    const auto resRes = reconstructVolumeBatch(infoB, params, roi, air, expBRes, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resRes.ok) << resRes.errorText.toStdString();
    EXPECT_EQ(resRes.slicesSkipped, 2);
    EXPECT_EQ(resRes.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirD, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 3) Same-size slice swap on committed slice_00000.tiff -> ledger SHA-256 catches it and recomputes slab 0!
    {
        QFile f(slicePath(outDirD, 0));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(sliceA2), sliceA2.size());
    }
    const auto resSwap = reconstructVolumeBatch(infoB, params, roi, air, expBRes, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resSwap.ok) << resSwap.errorText.toStdString();
    EXPECT_EQ(resSwap.slicesSkipped, 2);
    EXPECT_EQ(resSwap.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirD, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 4) Write failure on slab 1 -> slab 1 uncommitted; fixing dir & resuming completes accurately!
    ASSERT_TRUE(QDir().mkpath(outDirWF));
    const QString blocker = slicePath(outDirWF, 3);
    ASSERT_TRUE(QDir().mkpath(blocker));
    HelicalExportOptions expWF = expBOver;
    expWF.outputDir = outDirWF;
    const auto resWF = reconstructVolumeBatch(infoB, params, roi, air, expWF, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resWF.ok);
    ASSERT_TRUE(QDir(blocker).removeRecursively());
    HelicalExportOptions expWFRes = expWF;
    expWFRes.skipExistingSlabs = true;
    const auto resWFRes = reconstructVolumeBatch(infoB, params, roi, air, expWFRes, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resWFRes.ok) << resWFRes.errorText.toStdString();
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirWF, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 5) Overwrite with writeMetadataJson=false removes stale recon_metadata.json so later resume rejects cleanly
    HelicalExportOptions expNM = expBRef;
    expNM.outputDir = outDirNoMeta;
    ASSERT_TRUE(reconstructVolumeBatch(infoB, params, roi, air, expNM, HardwareProfile::CpuOnly, ov).ok);
    const QString nmMetaPath = QDir(outDirNoMeta).filePath(QStringLiteral("recon_metadata.json"));
    ASSERT_TRUE(QFileInfo::exists(nmMetaPath));
    HelicalExportOptions expNMOver = expNM;
    expNMOver.skipExistingSlabs = false;
    expNMOver.writeMetadataJson = false;
    ASSERT_TRUE(reconstructVolumeBatch(infoB, params, roi, air, expNMOver, HardwareProfile::CpuOnly, ov).ok);
    EXPECT_FALSE(QFileInfo::exists(nmMetaPath));
    HelicalExportOptions expNMRes = expNM;
    expNMRes.skipExistingSlabs = true;
    const auto resNMReject = reconstructVolumeBatch(infoB, params, roi, air, expNMRes, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resNMReject.ok);
    EXPECT_TRUE(resNMReject.errorText.contains(QStringLiteral("Resume rejected")));
}

TEST(HelicalReconTest, OfflineMidRunInputOverwriteAndAutoWindowTamperGuards) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString dataDirPath = tmp.filePath(QStringLiteral("raw_hel_mid"));
    const QString outARef = tmp.filePath(QStringLiteral("out_a_ref"));
    const QString outMid = tmp.filePath(QStringLiteral("out_mid"));
    const QString outCtrl = tmp.filePath(QStringLiteral("out_ctrl"));
    const QString outAuto = tmp.filePath(QStringLiteral("out_auto"));
    ASSERT_TRUE(QDir().mkpath(dataDirPath));

    auto readAll = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto slicePath = [](const QString &dir, int idx) {
        return QDir(dir).filePath(QStringLiteral("slice_%1.tiff").arg(idx, 5, 10, QLatin1Char('0')));
    };

    // 48 frames (2 turns x 24 projs/turn), 4 slices, slabNz=2 so slab 1 requires later frames not loaded by slab 0
    const DatasetScanInfo infoA = createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
    ASSERT_TRUE(infoA.valid);
    HelicalGeometryParams params = infoA.detectedParams;
    const HelicalRoiBox roi = infoA.suggestedRoi;
    std::vector<float> air(static_cast<std::size_t>(params.detRows) * params.detCols, 20000.0f);

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    HelicalExportOptions expBase;
    expBase.bitDepth = OutputBitDepth::UInt16;
    expBase.autoEstimateWindow = false;
    expBase.floatMin = 0.0f;
    expBase.floatMax = 0.05f;
    expBase.skipExistingSlabs = false;
    expBase.writeMetadataJson = true;

    HelicalExportOptions expARef = expBase;
    expARef.outputDir = outARef;
    ASSERT_TRUE(reconstructVolumeBatch(infoA, params, roi, air, expARef, HardwareProfile::CpuOnly, ov).ok);
    std::vector<QByteArray> refA(4);
    for (int z = 0; z < 4; ++z) refA[static_cast<std::size_t>(z)] = readAll(slicePath(outARef, z));

    // 1) P1 Helical: overwrite projections with B at completedSlabs == 1 (no cancel) ->
    //    either slab 1 detects B on disk & aborts uncommitted (then restoring A + resume gives 4/4 == A),
    //    or if RAM cache held verified A snapshot, output is still 4/4 pure A (zero B mixing!).
    HelicalExportOptions expMid = expBase;
    expMid.outputDir = outMid;
    bool overwrote = false;
    const auto resMid = reconstructVolumeBatch(
        infoA, params, roi, air, expMid, HardwareProfile::CpuOnly, ov, nullptr,
        [&](const ReconProgress &pr) {
            if (!overwrote && pr.completedSlabs >= 1) {
                overwrote = true;
                createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 15000.0f, 20000.0f);
            }
        });
    ASSERT_TRUE(overwrote);
    // Restore A on disk and resume
    const DatasetScanInfo infoARestored =
        createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
    ASSERT_TRUE(infoARestored.valid);
    if (!resMid.ok) {
        EXPECT_TRUE(resMid.errorText.contains(QStringLiteral("Input projection changed")));
        EXPECT_EQ(resMid.slicesWritten, 2);
        HelicalExportOptions expMidRes = expMid;
        expMidRes.skipExistingSlabs = true;
        const auto resRes = reconstructVolumeBatch(infoARestored, params, roi, air, expMidRes, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resRes.ok) << resRes.errorText.toStdString();
        EXPECT_EQ(resRes.slicesSkipped, 2);
        EXPECT_EQ(resRes.slicesWritten, 2);
    }
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outMid, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // Control group: rewriting identical A at completedSlabs == 1 succeeds with 4/4 == refA!
    HelicalExportOptions expCtrl = expBase;
    expCtrl.outputDir = outCtrl;
    bool rewroteA = false;
    const auto resCtrl = reconstructVolumeBatch(
        infoARestored, params, roi, air, expCtrl, HardwareProfile::CpuOnly, ov, nullptr,
        [&](const ReconProgress &pr) {
            if (!rewroteA && pr.completedSlabs >= 1) {
                rewroteA = true;
                createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
            }
        });
    ASSERT_TRUE(rewroteA);
    ASSERT_TRUE(resCtrl.ok) << resCtrl.errorText.toStdString();
    EXPECT_EQ(resCtrl.slicesWritten, 4);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outCtrl, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 2) P2 Helical: autoEstimateWindow=true -> tamper floatMax x2 & delete slice_00003.tiff ->
    //    MUST reject resume & preserve files; restoring unchanged JSON resumes cleanly (4/4 == autoRef)!
    HelicalExportOptions expAuto = expBase;
    expAuto.outputDir = outAuto;
    expAuto.autoEstimateWindow = true;
    expAuto.skipExistingSlabs = true;
    const auto resAutoBase = reconstructVolumeBatch(infoARestored, params, roi, air, expAuto, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoBase.ok) << resAutoBase.errorText.toStdString();
    std::vector<QByteArray> autoRef(4);
    for (int z = 0; z < 4; ++z) autoRef[static_cast<std::size_t>(z)] = readAll(slicePath(outAuto, z));

    const QString autoMetaPath = QDir(outAuto).filePath(QStringLiteral("recon_metadata.json"));
    const QJsonObject origAutoObj = QJsonDocument::fromJson(readAll(autoMetaPath)).object();
    ASSERT_GT(origAutoObj.value(QStringLiteral("floatMax")).toDouble(0.0), 0.0);

    QJsonObject tamperedObj = origAutoObj;
    tamperedObj.insert(QStringLiteral("floatMax"), origAutoObj.value(QStringLiteral("floatMax")).toDouble() * 2.0);
    {
        QFile f(autoMetaPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(tamperedObj).toJson(QJsonDocument::Indented));
    }
    const QByteArray tamperedBytes = readAll(autoMetaPath);
    ASSERT_TRUE(QFile::remove(slicePath(outAuto, 3)));

    const auto resAutoTamper = reconstructVolumeBatch(infoARestored, params, roi, air, expAuto, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resAutoTamper.ok);
    EXPECT_TRUE(resAutoTamper.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(autoMetaPath), tamperedBytes);
    EXPECT_EQ(readAll(slicePath(outAuto, 0)), autoRef[0]);
    EXPECT_FALSE(QFileInfo::exists(slicePath(outAuto, 3)));

    // Control group: rewrite original JSON unchanged -> resumes cleanly & matches autoRef byte-for-byte!
    {
        QFile f(autoMetaPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(origAutoObj).toJson(QJsonDocument::Indented));
    }
    const auto resAutoCtrl = reconstructVolumeBatch(infoARestored, params, roi, air, expAuto, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoCtrl.ok) << resAutoCtrl.errorText.toStdString();
    EXPECT_EQ(resAutoCtrl.slicesSkipped, 2);
    EXPECT_EQ(resAutoCtrl.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outAuto, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 3) P1 Helical auto-window overwrite exact repro: overwrite all frames with flat 20000.0f at first
    //    "Auto-estimating" callback -> first run aborts before writing metadata (slicesWritten=0);
    //    restoring A and resuming in the SAME dir must yield exact A floatMax and 4/4 == autoRef!
    const float refAutoFMax = resAutoBase.usedFloatMax;
    const QString outAutoMid = tmp.filePath(QStringLiteral("out_auto_mid"));
    HelicalExportOptions expAutoMid = expAuto;
    expAutoMid.outputDir = outAutoMid;
    bool overwroteAtAuto = false;
    const auto resAutoMidFail = reconstructVolumeBatch(
        infoARestored, params, roi, air, expAutoMid, HardwareProfile::CpuOnly, ov, nullptr,
        [&](const ReconProgress &pr) {
            if (!overwroteAtAuto && pr.stageText.contains(QStringLiteral("Auto-estimating"))) {
                overwroteAtAuto = true;
                createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 20000.0f, 20000.0f);
            }
        });
    ASSERT_TRUE(overwroteAtAuto);
    EXPECT_FALSE(resAutoMidFail.ok);
    EXPECT_TRUE(resAutoMidFail.errorText.contains(QStringLiteral("Input projection changed")));
    EXPECT_EQ(resAutoMidFail.slicesWritten, 0);
    EXPECT_FALSE(QFileInfo::exists(QDir(outAutoMid).filePath(QStringLiteral("recon_metadata.json"))));

    const DatasetScanInfo infoARestored2 =
        createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
    ASSERT_TRUE(infoARestored2.valid);
    const auto resAutoMidResume =
        reconstructVolumeBatch(infoARestored2, params, roi, air, expAutoMid, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoMidResume.ok) << resAutoMidResume.errorText.toStdString();
    EXPECT_EQ(resAutoMidResume.slicesSkipped, 0);
    EXPECT_EQ(resAutoMidResume.slicesWritten, 4);
    EXPECT_NEAR(resAutoMidResume.usedFloatMax, refAutoFMax, 1e-6f);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outAutoMid, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // Control group: rewriting identical A bytes at "Auto-estimating" succeeds directly with 4/4 == autoRef!
    const QString outAutoCtrl2 = tmp.filePath(QStringLiteral("out_auto_ctrl2"));
    HelicalExportOptions expAutoCtrl2 = expAuto;
    expAutoCtrl2.outputDir = outAutoCtrl2;
    bool rewroteAtAuto = false;
    const auto resAutoCtrl2 = reconstructVolumeBatch(
        infoARestored2, params, roi, air, expAutoCtrl2, HardwareProfile::CpuOnly, ov, nullptr,
        [&](const ReconProgress &pr) {
            if (!rewroteAtAuto && pr.stageText.contains(QStringLiteral("Auto-estimating"))) {
                rewroteAtAuto = true;
                createSyntheticRawHelicalDataset(QDir(dataDirPath), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
            }
        });
    ASSERT_TRUE(rewroteAtAuto);
    ASSERT_TRUE(resAutoCtrl2.ok) << resAutoCtrl2.errorText.toStdString();
    EXPECT_NEAR(resAutoCtrl2.usedFloatMax, refAutoFMax, 1e-6f);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outAutoCtrl2, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 4) Pre-existing empty-ledger recon_metadata.json with stale/wrong floatMax (valid seal, committedSlices={}) ->
    //    must re-estimate window from verified A instead of trusting empty ledger!
    const QString outEmptyLedger = tmp.filePath(QStringLiteral("out_empty_ledger"));
    ASSERT_TRUE(QDir().mkpath(outEmptyLedger));
    {
        QJsonObject staleEmpty = origAutoObj;
        staleEmpty.insert(QStringLiteral("floatMax"), 0.0001);
        OfflineSlabLedger emptyLed;
        emptyLed.runGeneration = generateOfflineRunGeneration();
        writeOfflineSlabLedgerToJson(&staleEmpty, emptyLed);
        ASSERT_TRUE(writeMetadataJsonAtomic(
            QDir(outEmptyLedger).filePath(QStringLiteral("recon_metadata.json")), staleEmpty));
    }
    HelicalExportOptions expEmptyLed = expAuto;
    expEmptyLed.outputDir = outEmptyLedger;
    const auto resEmptyLed =
        reconstructVolumeBatch(infoARestored2, params, roi, air, expEmptyLed, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resEmptyLed.ok) << resEmptyLed.errorText.toStdString();
    EXPECT_NEAR(resEmptyLed.usedFloatMax, refAutoFMax, 1e-6f);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outEmptyLedger, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 5) Cross-version legacy Helical non-empty auto-window regressions (2-slice & 4-slice poisoned -> REJECT,
    //    normal legacy auto-window -> SUCCEEDS 4/4, legacy fixed-window -> ZERO forced migration)
    for (int legacyWritten : {2, 4}) {
        const QString legDir = tmp.filePath(QStringLiteral("out_hel_legacy_poison_%1").arg(legacyWritten));
        ASSERT_TRUE(QDir().mkpath(legDir));
        HelicalExportOptions expWrong = expBase;
        expWrong.outputDir = legDir;
        expWrong.autoEstimateWindow = false;
        expWrong.floatMin = 0.0f;
        expWrong.floatMax = 0.0001f;
        expWrong.skipExistingSlabs = false;
        std::atomic<bool> cancelFlag{false};
        const auto r = reconstructVolumeBatch(
            infoARestored2, params, roi, air, expWrong, HardwareProfile::CpuOnly, ov, &cancelFlag,
            [&](const ReconProgress &pr) {
                if (legacyWritten == 2 && pr.completedSlabs >= 1) cancelFlag.store(true);
            });
        ASSERT_EQ(r.slicesWritten, legacyWritten);

        QJsonObject legacyObj = origAutoObj;
        legacyObj.insert(QStringLiteral("floatMin"), 0.0);
        legacyObj.insert(QStringLiteral("floatMax"), 0.0001);
        OfflineSlabLedger leg;
        leg.runGeneration = generateOfflineRunGeneration();
        leg.autoWindowVerificationVersion = 0; // legacy V1 seal
        for (int z = 0; z < legacyWritten; ++z) {
            CommittedSliceRecord rec;
            ASSERT_TRUE(computeSliceFileRecord(slicePath(legDir, z), &rec));
            leg.committedSlices[z] = rec;
        }
        writeOfflineSlabLedgerToJson(&legacyObj, leg);
        const QString mp = QDir(legDir).filePath(QStringLiteral("recon_metadata.json"));
        ASSERT_TRUE(writeMetadataJsonAtomic(mp, legacyObj));

        const QByteArray metaBefore = readAll(mp);
        const QByteArray s0Before = readAll(slicePath(legDir, 0));
        HelicalExportOptions expLeg = expAuto;
        expLeg.outputDir = legDir;
        const auto resLegRej =
            reconstructVolumeBatch(infoARestored2, params, roi, air, expLeg, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(resLegRej.ok) << "legacyWritten=" << legacyWritten;
        EXPECT_TRUE(resLegRej.errorText.contains(QStringLiteral("Resume rejected")));
        EXPECT_EQ(readAll(mp), metaBefore);
        EXPECT_EQ(readAll(slicePath(legDir, 0)), s0Before);
    }

    // Normal legacy 2-slice Helical auto-window (true A window, V1 seal) -> resumes cleanly & matches autoRef 4/4!
    {
        const QString normDir = tmp.filePath(QStringLiteral("out_hel_legacy_normal_auto"));
        ASSERT_TRUE(QDir().mkpath(normDir));
        for (int z = 0; z < 2; ++z) {
            QFile f(slicePath(normDir, z));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(f.write(autoRef[static_cast<std::size_t>(z)]), autoRef[static_cast<std::size_t>(z)].size());
        }
        QJsonObject normObj = origAutoObj;
        OfflineSlabLedger leg;
        leg.runGeneration = generateOfflineRunGeneration();
        leg.autoWindowVerificationVersion = 0;
        for (int z = 0; z < 2; ++z) {
            CommittedSliceRecord rec;
            ASSERT_TRUE(computeSliceFileRecord(slicePath(normDir, z), &rec));
            leg.committedSlices[z] = rec;
        }
        writeOfflineSlabLedgerToJson(&normObj, leg);
        ASSERT_TRUE(writeMetadataJsonAtomic(QDir(normDir).filePath(QStringLiteral("recon_metadata.json")), normObj));

        HelicalExportOptions expNorm = expAuto;
        expNorm.outputDir = normDir;
        const auto resNorm =
            reconstructVolumeBatch(infoARestored2, params, roi, air, expNorm, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resNorm.ok) << resNorm.errorText.toStdString();
        EXPECT_EQ(resNorm.slicesSkipped, 2);
        EXPECT_EQ(resNorm.slicesWritten, 2);
        EXPECT_NEAR(resNorm.usedFloatMax, refAutoFMax, 1e-6f);
        for (int z = 0; z < 4; ++z) {
            EXPECT_EQ(readAll(slicePath(normDir, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
        }
    }

    // Legacy fixed-window Helical directory (V1 seal) -> zero forced migration!
    {
        const QString fixDir = tmp.filePath(QStringLiteral("out_hel_legacy_fixed"));
        HelicalExportOptions expFix = expBase;
        expFix.outputDir = fixDir;
        expFix.skipExistingSlabs = true;
        ASSERT_TRUE(reconstructVolumeBatch(infoARestored2, params, roi, air, expFix, HardwareProfile::CpuOnly, ov).ok);
        const QJsonObject fixMeta = QJsonDocument::fromJson(readAll(QDir(fixDir).filePath(QStringLiteral("recon_metadata.json")))).object();
        EXPECT_FALSE(fixMeta.contains(QStringLiteral("autoWindowVerificationVersion")));
        ASSERT_TRUE(QFile::remove(slicePath(fixDir, 3)));
        const auto resFix =
            reconstructVolumeBatch(infoARestored2, params, roi, air, expFix, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resFix.ok) << resFix.errorText.toStdString();
        EXPECT_EQ(resFix.slicesSkipped, 2);
        EXPECT_EQ(resFix.slicesWritten, 2);
        for (int z = 0; z < 4; ++z) {
            EXPECT_EQ(readAll(slicePath(fixDir, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
        }
    }

    // 6) Narrow-window (~1e-4 span) Helical regression: scale every frame pixel p -> air * pow(p / air, 0.000426f)
    //    (true floatMax ~0.0001057 vs wrong 0.0001). Both v0 and v1 poisoned 2/4-slice dirs MUST REJECT
    //    without altering files; normal narrow-window v0/v1 controls resume with 0 pixel diff!
    {
        const QString narrowDir = tmp.filePath(QStringLiteral("raw_hel_narrow"));
        ASSERT_TRUE(QDir().mkpath(narrowDir));
        const DatasetScanInfo infoNarrow =
            createSyntheticRawHelicalDataset(QDir(narrowDir), 48, 32, 32, 32, 1.0, 10000.0f, 20000.0f);
        ASSERT_TRUE(infoNarrow.valid);
        for (const QString &fp : infoNarrow.framePaths) {
            QFile f(fp);
            ASSERT_TRUE(f.open(QIODevice::ReadOnly));
            QByteArray raw = f.readAll();
            f.close();
            ASSERT_EQ(raw.size(), static_cast<qint64>(48 * 32 * sizeof(float)));
            auto *px = reinterpret_cast<float *>(raw.data());
            for (int i = 0; i < 48 * 32; ++i) {
                px[i] = 20000.0f * std::pow(std::max(1.0f, px[i]) / 20000.0f, 0.000426f);
            }
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(f.write(raw), raw.size());
            f.close();
        }

        const QString outNarrowRef = tmp.filePath(QStringLiteral("out_hel_narrow_ref"));
        HelicalExportOptions expNarrow = expAuto;
        expNarrow.outputDir = outNarrowRef;
        const auto resNarrowRef =
            reconstructVolumeBatch(infoNarrow, params, roi, air, expNarrow, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resNarrowRef.ok) << resNarrowRef.errorText.toStdString();
        const float narrowFMax = resNarrowRef.usedFloatMax;
        ASSERT_GT(narrowFMax, 0.000101f);
        ASSERT_LT(narrowFMax, 0.00015f);
        std::vector<QByteArray> narrowRef(4);
        for (int z = 0; z < 4; ++z) narrowRef[static_cast<std::size_t>(z)] = readAll(slicePath(outNarrowRef, z));
        const QJsonObject origNarrowObj =
            QJsonDocument::fromJson(readAll(QDir(outNarrowRef).filePath(QStringLiteral("recon_metadata.json")))).object();

        for (int priorVer : {0, 1}) {
            for (int writtenSlices : {2, 4}) {
                const QString d = tmp.filePath(QStringLiteral("out_hel_narrow_poison_v%1_%2").arg(priorVer).arg(writtenSlices));
                ASSERT_TRUE(QDir().mkpath(d));
                HelicalExportOptions expW = expBase;
                expW.outputDir = d;
                expW.autoEstimateWindow = false;
                expW.floatMin = 0.0f;
                expW.floatMax = 0.0001f;
                expW.skipExistingSlabs = false;
                std::atomic<bool> cFlag{false};
                const auto rw = reconstructVolumeBatch(
                    infoNarrow, params, roi, air, expW, HardwareProfile::CpuOnly, ov, &cFlag,
                    [&](const ReconProgress &pr) {
                        if (writtenSlices == 2 && pr.completedSlabs >= 1) cFlag.store(true);
                    });
                ASSERT_EQ(rw.slicesWritten, writtenSlices);

                QJsonObject legObj = origNarrowObj;
                legObj.insert(QStringLiteral("floatMin"), 0.0);
                legObj.insert(QStringLiteral("floatMax"), 0.0001);
                OfflineSlabLedger leg;
                leg.runGeneration = generateOfflineRunGeneration();
                leg.autoWindowVerificationVersion = priorVer;
                for (int z = 0; z < writtenSlices; ++z) {
                    CommittedSliceRecord rec;
                    ASSERT_TRUE(computeSliceFileRecord(slicePath(d, z), &rec));
                    leg.committedSlices[z] = rec;
                }
                writeOfflineSlabLedgerToJson(&legObj, leg);
                const QString mp = QDir(d).filePath(QStringLiteral("recon_metadata.json"));
                ASSERT_TRUE(writeMetadataJsonAtomic(mp, legObj));
                const QByteArray metaBefore = readAll(mp);
                const QByteArray s0Before = readAll(slicePath(d, 0));

                HelicalExportOptions expTry = expNarrow;
                expTry.outputDir = d;
                const auto resRej =
                    reconstructVolumeBatch(infoNarrow, params, roi, air, expTry, HardwareProfile::CpuOnly, ov);
                EXPECT_FALSE(resRej.ok) << "priorVer=" << priorVer << " written=" << writtenSlices;
                EXPECT_TRUE(resRej.errorText.contains(QStringLiteral("Resume rejected")));
                EXPECT_EQ(readAll(mp), metaBefore);
                EXPECT_EQ(readAll(slicePath(d, 0)), s0Before);
            }

            // Normal narrow-window control (true narrowFMax, 2 slices under v0 or v1) -> resumes with 0 diff!
            const QString ctrlD = tmp.filePath(QStringLiteral("out_hel_narrow_ctrl_v%1").arg(priorVer));
            ASSERT_TRUE(QDir().mkpath(ctrlD));
            for (int z = 0; z < 2; ++z) {
                QFile f(slicePath(ctrlD, z));
                ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
                ASSERT_EQ(f.write(narrowRef[static_cast<std::size_t>(z)]), narrowRef[static_cast<std::size_t>(z)].size());
            }
            QJsonObject ctrlObj = origNarrowObj;
            OfflineSlabLedger ctrlLeg;
            ctrlLeg.runGeneration = generateOfflineRunGeneration();
            ctrlLeg.autoWindowVerificationVersion = priorVer;
            for (int z = 0; z < 2; ++z) {
                CommittedSliceRecord rec;
                ASSERT_TRUE(computeSliceFileRecord(slicePath(ctrlD, z), &rec));
                ctrlLeg.committedSlices[z] = rec;
            }
            writeOfflineSlabLedgerToJson(&ctrlObj, ctrlLeg);
            ASSERT_TRUE(writeMetadataJsonAtomic(QDir(ctrlD).filePath(QStringLiteral("recon_metadata.json")), ctrlObj));
            HelicalExportOptions expCtrlN = expNarrow;
            expCtrlN.outputDir = ctrlD;
            const auto resCtrlN =
                reconstructVolumeBatch(infoNarrow, params, roi, air, expCtrlN, HardwareProfile::CpuOnly, ov);
            ASSERT_TRUE(resCtrlN.ok) << "priorVer=" << priorVer << ": " << resCtrlN.errorText.toStdString();
            EXPECT_EQ(resCtrlN.slicesSkipped, 2);
            EXPECT_EQ(resCtrlN.slicesWritten, 2);
            for (int z = 0; z < 4; ++z) {
                EXPECT_EQ(readAll(slicePath(ctrlD, z)), narrowRef[static_cast<std::size_t>(z)]) << "slice=" << z;
            }
        }
    }
}

TEST(HelicalReconTest, AsyncDoubleBufferedWriteLifetimeAcrossSlabs) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString dataDirPath = tmp.filePath(QStringLiteral("raw_async"));
    ASSERT_TRUE(QDir().mkpath(dataDirPath));
    const DatasetScanInfo info = createSyntheticRawHelicalDataset(QDir(dataDirPath), 24, 32, 64, 32, 2.0, 12000.0f, 20000.0f);

    HelicalGeometryParams params = info.detectedParams;
    const HelicalRoiBox roi{-8.0, 8.0, -8.0, 8.0, -6.0, 6.0}; // 8x8x6 slices -> 3 slabs of 2
    std::vector<float> air(static_cast<std::size_t>(params.detRows) * params.detCols, 20000.0f);

    HelicalExportOptions expOpts;
    expOpts.outputDir = tmp.filePath(QStringLiteral("async_out"));
    expOpts.bitDepth = OutputBitDepth::UInt16;
    expOpts.autoEstimateWindow = false;
    expOpts.floatMin = 0.0f;
    expOpts.floatMax = 0.05f;
    expOpts.skipExistingSlabs = false;
    expOpts.writeMetadataJson = true;

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    // Confirm schedule enables async double-buffered writing for this test
    const HardwareCaps caps = probeHardwareCaps();
    const HardwareSchedule sched = computeHardwareSchedule(
        caps, params, roi, HardwareProfile::CpuOnly, ov, OutputBitDepth::UInt16);
    ASSERT_TRUE(sched.asyncDoubleBufferWrite) << "Expected 2xAsyncW enabled on host for tiny 8x8x2 slab";

    // Precompute exact expected nViews for each of the 3 slabs
    std::set<int> expectedViews;
    for (int s = 0; s < 3; ++s) {
        const double z0 = roi.zMinMm + static_cast<double>(s * 2) * params.voxelSizeMm;
        const double z1 = z0 + 2.0 * params.voxelSizeMm;
        int kLo = 0, kHi = 0;
        computeRequiredViewRange(params, roi, z0, z1, &kLo, &kHi);
        expectedViews.insert(kHi - kLo + 1);
    }

    // Deliberately block inside the async write thread's completion callback so writes outlive
    // the while-loop iteration scope and final iteration exit before joinPendingWrite().
    std::mutex cbMu;
    std::vector<int> reportedSlabViews;
    auto cb = [&](const ReconProgress &pr) {
        if (pr.stageText.startsWith(QStringLiteral("Completed slab"))) {
            std::this_thread::sleep_for(std::chrono::milliseconds(40));
            std::lock_guard<std::mutex> lk(cbMu);
            EXPECT_EQ(pr.currentView, pr.slabViews);
            EXPECT_GT(pr.slabViews, 0);
            EXPECT_TRUE(expectedViews.count(pr.slabViews) > 0)
                << "Unexpected slabViews=" << pr.slabViews;
            reportedSlabViews.push_back(pr.slabViews);
        }
    };

    const ReconBatchResult res =
        reconstructVolumeBatch(info, params, roi, air, expOpts, HardwareProfile::CpuOnly, ov, nullptr, cb);
    ASSERT_TRUE(res.ok) << res.errorText.toStdString();
    EXPECT_EQ(res.slicesWritten, 6);
    EXPECT_EQ(reportedSlabViews.size(), 3U);

    const int nx = roi.nx(params.voxelSizeMm);
    const int ny = roi.ny(params.voxelSizeMm);
    for (int iz = 0; iz < 6; ++iz) {
        const QString p = QDir(expOpts.outputDir).filePath(QStringLiteral("slice_%1.tiff").arg(iz, 5, 10, QLatin1Char('0')));
        EXPECT_TRUE(validateExistingSliceTiff(p, nx, ny, OutputBitDepth::UInt16)) << p.toStdString();
    }
}

TEST(HelicalReconTest, SchedulerToRuntimePrefetchBudgetCoupling) {
    constexpr std::uint64_t kMiB = 1024ULL * 1024ULL;
    constexpr std::uint64_t kGiB = 1024ULL * kMiB;

    // Exact reviewer counterexample: 24 cores, 32 GiB GPU (30 GiB free VRAM), 1 GiB free RAM, Float32 export
    HardwareCaps caps1G;
    caps1G.cudaCompiled = true;
    caps1G.logicalCpuCores = 24;
    caps1G.totalRamBytes = 8ULL * kGiB;
    caps1G.freeRamBytes = 1ULL * kGiB;
    GpuDeviceInfo gpu32;
    gpu32.deviceId = 0;
    gpu32.name = QStringLiteral("32GB GPU");
    gpu32.totalVramBytes = 32ULL * kGiB;
    gpu32.freeVramBytes = 30ULL * kGiB;
    caps1G.gpus.push_back(gpu32);

    HelicalGeometryParams geom;
    HelicalRoiBox fullRoi{-34.0, 34.0, -34.0, 34.0, -188.0, 189.0};
    const HardwareSchedule sched = computeHardwareSchedule(
        caps1G, geom, fullRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::Float32);

    EXPECT_FALSE(sched.memoryInsufficient);
    EXPECT_EQ(sched.prefetchQueueDepth, 2);
    EXPECT_LE(sched.ioReaderThreads, sched.prefetchQueueDepth);
    EXPECT_LT(sched.estimatedHostRamBytes, caps1G.freeRamBytes);

    // Build a 40-frame synthetic dataset and verify ParallelProjectionStream honors the scheduled
    // prefetch window and in-flight reader thread bound (NOT 32 frames / 8 threads!).
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const DatasetScanInfo info = createSyntheticRawHelicalDataset(QDir(tmp.path()), 16, 16, 40, 40, 1.0, 10000.0f, 20000.0f);
    std::vector<int> indices;
    indices.reserve(40);
    for (int i = 0; i < 40; ++i) indices.push_back(i);

    ParallelProjectionStream stream(info, info.detectedParams, indices, 1, HardwareProfile::AutoMaximize,
                                    /*populateCache=*/false, nullptr, /*forceExactFloat32Cache=*/true,
                                    sched.batchProjCacheBudgetBytes, sched.ioReaderThreads, sched.prefetchQueueDepth);
    EXPECT_LE(stream.windowSize(), static_cast<std::size_t>(sched.prefetchQueueDepth));
    EXPECT_EQ(stream.windowSize(), 2U);
    EXPECT_LE(stream.readerThreadsUsed(), static_cast<int>(stream.windowSize()));

    // Verify true runtime allocation for the 3031x2023 geometry using actual stream.windowSize() stays < 1 GiB
    const std::uint64_t nx = static_cast<std::uint64_t>(fullRoi.nx(geom.voxelSizeMm));
    const std::uint64_t ny = static_cast<std::uint64_t>(fullRoi.ny(geom.voxelSizeMm));
    const std::uint64_t oneFrameBytes =
        static_cast<std::uint64_t>(geom.detRows) * static_cast<std::uint64_t>(geom.detCols) * sizeof(float);
    const std::uint64_t runtimeTotalBytes =
        static_cast<std::uint64_t>(sched.slabNz) * nx * ny * sizeof(float) +
        (static_cast<std::uint64_t>(stream.windowSize()) + 2ULL) * oneFrameBytes;
    EXPECT_LE(runtimeTotalBytes, sched.estimatedHostRamBytes);
    EXPECT_LT(runtimeTotalBytes, caps1G.freeRamBytes);

    // Stream through all 40 frames under windowSize==2 to verify no deadlock/regression
    for (std::size_t i = 0; i < indices.size(); ++i) {
        std::shared_ptr<const std::vector<float>> f;
        QString err;
        ASSERT_TRUE(stream.next(i, &f, &err)) << err.toStdString();
        ASSERT_NE(f, nullptr);
        EXPECT_EQ(f->size(), static_cast<std::size_t>(16 * 16));
    }

    // Even if a caller passes 8 reader threads with prefetchWindowOverride=2, runtime caps both to 2
    ParallelProjectionStream cappedStream(info, info.detectedParams, indices, 1, HardwareProfile::AutoMaximize,
                                          false, nullptr, true, 0, /*readerThreadsOverride=*/8, /*prefetchWindowOverride=*/2);
    EXPECT_EQ(cappedStream.windowSize(), 2U);
    EXPECT_EQ(cappedStream.readerThreadsUsed(), 2);

    // Regression: wide detectors (e.g. 2173 cols @ 0.03645 mm/px -> 79.2 mm iso width) must not
    // have suggestedRoi hard-capped at 34.0 mm, which previously clipped off-center rods during COR.
    QTemporaryDir wideDir;
    ASSERT_TRUE(wideDir.isValid());
    {
        QFile ini(wideDir.filePath(QStringLiteral("header.ini")));
        ASSERT_TRUE(ini.open(QIODevice::WriteOnly | QIODevice::Text));
        ini.write("[Reconstruction]\nfFOD=237.915\nfFDD=907.288\nfPlxelSize=0.139\n"
                  "[CTScan]\nnTotalFrames=2\n[Spiral]\nfSpiralPitch=85\nnSpiralTurnsCount=5\nnProjectionNum=1440\n");
    }
    const QString projSub = wideDir.filePath(QStringLiteral("Projection Data"));
    ASSERT_TRUE(QDir().mkpath(projSub));
    // Write 2 tiny 2173x16 UInt16 TIFF projections so scanProjectionDataset detects detCols=2173
    std::vector<float> pix(static_cast<std::size_t>(2173) * 16, 15000.0f);
    for (int f = 0; f < 2; ++f) {
        QString tErr;
        ASSERT_TRUE(saveSliceTiffUInt16(
            QDir(projSub).filePath(QStringLiteral("proj_%1.tiff").arg(f, 4, 10, QLatin1Char('0'))),
            pix.data(), 2173, 16, 0.0f, 65535.0f, 0.139, &tErr))
            << tErr.toStdString();
    }
    const DatasetScanInfo wideInfo = scanProjectionDataset(projSub);
    ASSERT_TRUE(wideInfo.valid) << wideInfo.errorText.toStdString();
    EXPECT_EQ(wideInfo.detectedParams.detCols, 2173);
    EXPECT_GT(wideInfo.suggestedRoi.xMaxMm, 37.5) << "Wide detector suggestedRoi must exceed old 34.0 mm cap";
    EXPECT_LT(wideInfo.suggestedRoi.xMinMm, -37.5);
}

TEST(HelicalReconTest, RealDatasetEndToEndRvctAndTiff) {
    const QString rvctDir = qEnvironmentVariable("CT_HELICAL_REAL_RVCT_DIR");
    if (rvctDir.isEmpty() || !QDir(rvctDir).exists()) {
        GTEST_SKIP() << "Set CT_HELICAL_REAL_RVCT_DIR to run the real-dataset end-to-end test";
    }

    const DatasetScanInfo info = scanProjectionDataset(rvctDir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    EXPECT_EQ(info.format, ProjectionFormat::RvctFloat32);
    EXPECT_EQ(info.framePaths.size(), 7200);
    EXPECT_NEAR(info.detectedParams.sodMm, 237.9147, 0.1);
    EXPECT_NEAR(info.detectedParams.sddMm, 907.2879, 0.1);
    EXPECT_NEAR(info.detectedParams.pitchMmPerTurn, 85.0, 0.1);
    EXPECT_EQ(info.detectedParams.detRows, 3031);
    EXPECT_EQ(info.detectedParams.detCols, 2023);

    HelicalGeometryParams params = info.detectedParams;
    std::vector<float> air;
    QString airSummary, err;
    ASSERT_TRUE(estimateAirField(info, params, &air, &airSummary, &err)) << err.toStdString();
    std::printf("[RealTest] Air: %s\n", airSummary.toUtf8().constData());

    const OrthogonalScoutResult scouts = buildOrthogonalHelicalScouts(info, params, air);
    ASSERT_TRUE(scouts.ok) << scouts.errorText.toStdString();
    EXPECT_GT(scouts.width, 200);
    EXPECT_GT(scouts.height, 400);
    EXPECT_EQ(scouts.front0Deg.size(), static_cast<std::size_t>(scouts.width) * scouts.height);
    EXPECT_EQ(scouts.back180Deg.size(), static_cast<std::size_t>(scouts.width) * scouts.height);
    EXPECT_EQ(scouts.side90Deg.size(), static_cast<std::size_t>(scouts.width) * scouts.height);
    EXPECT_EQ(scouts.side270Deg.size(), static_cast<std::size_t>(scouts.width) * scouts.height);
    EXPECT_LT(scouts.validZMinMm, scouts.validZMaxMm);
    std::printf("[RealTest] Scouts (4-angle): %dx%d u=[%.1f, %.1f] z=[%.1f, %.1f] validZ=[%.1f, %.1f]\n",
                scouts.width, scouts.height, scouts.uMinMm, scouts.uMaxMm,
                scouts.zMinMm, scouts.zMaxMm, scouts.validZMinMm, scouts.validZMaxMm);

    HelicalRoiBox roi = info.suggestedRoi;
    roi.xMinMm = -34.0;
    roi.xMaxMm = 34.0;
    roi.yMinMm = -34.0;
    roi.yMaxMm = 34.0;

    CorSearchOptions corOpts;
    corOpts.zMm = 0.0;
    corOpts.useProjectionCoarseInit = true;
    corOpts.coarseHalfRangePx = 28.0;
    corOpts.coarseStepPx = 4.0;
    corOpts.fineHalfRangePx = 3.0;
    corOpts.fineStepPx = 0.5;
    corOpts.previewBinFactor = 2;

    const CorSearchResult corRes = calibrateCorTwoStage(info, params, roi, air, corOpts, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(corRes.ok) << corRes.errorText.toStdString();
    std::printf("[RealTest] COR: %s (candidates=%zu)\n", corRes.summary.toUtf8().constData(), corRes.fineCandidates.size());
    for (const auto &c : corRes.fineCandidates) {
        std::printf("  cand COR=%.2f sharp=%.6g tv=%.6g comb=%.6g\n",
                    c.uCorPx, c.sharpnessScore, c.tvScore, c.combinedScore);
    }
    EXPECT_NEAR(corRes.bestCorPx, 997.0, 2.0);

    // Single-slice full-resolution reconstruction at z = +162.42 mm (slice_09622)
    params.uCorPx = 997.0;
    const ReconSliceResult slice = reconstructSingleSlice(info, params, roi, air, 162.42, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(slice.ok) << slice.errorText.toStdString();
    std::printf("[RealTest] Slice#1 z=+162.42: %dx%d in %.2fs (%s) min=%.5f max=%.5f p01=%.5f p995=%.5f\n",
                slice.width, slice.height, slice.elapsedSec, slice.backendUsed.toUtf8().constData(),
                slice.minVal, slice.maxVal, slice.p01Val, slice.p995Val);
    EXPECT_GE(slice.width, 1800);
    EXPECT_GE(slice.height, 1800);
    EXPECT_GT(slice.p995Val, 0.015f);

    // Second preview at same Z with nudged COR (tests RAM projection cache acceleration!)
    params.uCorPx = 997.5;
    const ReconSliceResult slice2 = reconstructSingleSlice(info, params, roi, air, 162.42, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(slice2.ok) << slice2.errorText.toStdString();
    std::printf("[RealTest] Slice#2 z=+162.42 (COR=997.5): %dx%d in %.2fs (%s)\n",
                slice2.width, slice2.height, slice2.elapsedSec, slice2.backendUsed.toUtf8().constData());
    clearHelicalProjectionCache();

    // Also verify 16-bit lossless TIFF dataset auto-scan when provided
    const QString tiffDir = qEnvironmentVariable("CT_HELICAL_REAL_TIFF_DIR");
    if (!tiffDir.isEmpty() && QDir(tiffDir).exists()) {
        const DatasetScanInfo tiffInfo = scanProjectionDataset(tiffDir);
        ASSERT_TRUE(tiffInfo.valid) << tiffInfo.errorText.toStdString();
        EXPECT_EQ(tiffInfo.format, ProjectionFormat::TiffUInt16);
        EXPECT_EQ(tiffInfo.framePaths.size(), 7200);
        EXPECT_EQ(tiffInfo.detectedParams.detRows, 3031);
        EXPECT_EQ(tiffInfo.detectedParams.detCols, 2023);
        std::printf("[RealTest] TIFF scan OK: %s\n", tiffInfo.metadataSourceSummary.toUtf8().constData());
    }
}

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
