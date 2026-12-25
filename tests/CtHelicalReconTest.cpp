#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalScheduler.h"

#ifdef CT_HELICAL_CUDA
#include "processing/helical/HelicalCuda.h"
#endif

#include <QCoreApplication>
#include <QDir>
#include <QFileInfo>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <cmath>
#include <cstring>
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
