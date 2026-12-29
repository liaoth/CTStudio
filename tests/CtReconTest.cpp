#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalKatsevichCpu.h"
#include "processing/helical/HelicalRawIO.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconArtifactStages.h"
#include "processing/recon/ReconBatchQueue.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconRouter.h"
#include "processing/recon/ReconVCenterCalibrator.h"
#include "processing/recon/ReconScheduler.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QTemporaryDir>
#include <QtEndian>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <numeric>
#include <vector>

namespace {

using namespace ct::recon;

struct PhantomSpec {
    ReconGeometry geom;
    ReconRoiBox roi;
    std::vector<float> volZyx;
    int nx = 0;
    int ny = 0;
    int nz = 0;
    double offCxMm = 5.0;
    double offCyMm = -3.0;
    double offRadiusMm = 3.5;
    double bgRadiusMm = 14.0;
};

PhantomSpec makeCylinderAndOffCenterSpherePhantom(int numAngles = 90,
                                                  double angularSpanDeg = 360.0,
                                                  int detRows = 48,
                                                  int detCols = 96,
                                                  double uCorShiftPx = 0.0,
                                                  bool offsetScan = false) {
    PhantomSpec s;
    auto &g = s.geom;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.detRows = detRows;
    g.detCols = detCols;
    g.totalFrames = numAngles;
    g.uCorPx = 0.5 * static_cast<double>(detCols - 1) + uCorShiftPx;
    g.vCenterPx = 0.5 * static_cast<double>(detRows - 1);
    g.startAngleDeg = 0.0;
    g.angularSpanDeg = angularSpanDeg;
    g.offsetScan = offsetScan;
    g.filterKernel = FdkFilterKernel::RamLak;
    g.projectorModel = ProjectorModel::SeparableFootprint;

    s.roi = {-20.0, 20.0, -20.0, 20.0, -8.0, 8.0};
    s.nx = s.roi.nx(g.voxelWidthMm);
    s.ny = s.roi.ny(g.voxelWidthMm);
    s.nz = s.roi.nz(g.voxelHeightMm);
    s.volZyx.assign(static_cast<std::size_t>(s.nz) * s.ny * s.nx, 0.0f);

    for (int iz = 0; iz < s.nz; ++iz) {
        const double z = s.roi.zMinMm + (static_cast<double>(iz) + 0.5) * g.voxelHeightMm;
        for (int iy = 0; iy < s.ny; ++iy) {
            const double y = s.roi.yMinMm + (static_cast<double>(iy) + 0.5) * g.voxelWidthMm;
            for (int ix = 0; ix < s.nx; ++ix) {
                const double x = s.roi.xMinMm + (static_cast<double>(ix) + 0.5) * g.voxelWidthMm;
                float val = 0.0f;
                const double rBg = std::hypot(x, y);
                if (rBg <= s.bgRadiusMm && std::abs(z) <= 6.5) {
                    val = 0.02f;
                }
                const double rSp = std::sqrt((x - s.offCxMm) * (x - s.offCxMm) +
                                             (y - s.offCyMm) * (y - s.offCyMm) + z * z);
                if (rSp <= s.offRadiusMm) {
                    val = 0.06f;
                }
                s.volZyx[(static_cast<std::size_t>(iz) * s.ny + iy) * s.nx + ix] = val;
            }
        }
    }
    return s;
}

double sliceRegionMean(const std::vector<float> &vol,
                       int nx,
                       int ny,
                       int iz,
                       const ReconRoiBox &roi,
                       double voxMm,
                       double cx,
                       double cy,
                       double rMin,
                       double rMax) {
    double sum = 0.0;
    int cnt = 0;
    const std::size_t base = static_cast<std::size_t>(iz) * nx * ny;
    for (int iy = 0; iy < ny; ++iy) {
        const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * voxMm;
        for (int ix = 0; ix < nx; ++ix) {
            const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * voxMm;
            const double r = std::hypot(x - cx, y - cy);
            if (r >= rMin && r <= rMax) {
                sum += vol[base + static_cast<std::size_t>(iy) * nx + ix];
                ++cnt;
            }
        }
    }
    return cnt > 0 ? (sum / cnt) : 0.0;
}

double sliceRegionStdDev(const std::vector<float> &vol,
                         int nx,
                         int ny,
                         int iz,
                         const ReconRoiBox &roi,
                         double voxMm,
                         double rMin,
                         double rMax) {
    std::vector<double> vals;
    const std::size_t base = static_cast<std::size_t>(iz) * nx * ny;
    for (int iy = 0; iy < ny; ++iy) {
        const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * voxMm;
        for (int ix = 0; ix < nx; ++ix) {
            const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * voxMm;
            const double r = std::hypot(x, y);
            if (r >= rMin && r <= rMax) {
                vals.push_back(vol[base + static_cast<std::size_t>(iy) * nx + ix]);
            }
        }
    }
    if (vals.size() < 4) return 0.0;
    const double mean = std::accumulate(vals.begin(), vals.end(), 0.0) / static_cast<double>(vals.size());
    double sq = 0.0;
    for (double v : vals) sq += (v - mean) * (v - mean);
    return std::sqrt(sq / static_cast<double>(vals.size()));
}

bool writeSyntheticRvctDataset(const QString &dir,
                               const ReconGeometry &geom,
                               const std::vector<float> &attProj,
                               float i0 = 40000.0f) {
    QDir().mkpath(dir);
    const std::size_t framePix = static_cast<std::size_t>(geom.detRows) * geom.detCols;
    for (int v = 0; v < geom.totalFrames; ++v) {
        QByteArray hdr(256, '\0');
        auto putU32 = [&](int idx, std::uint32_t val) {
            qToLittleEndian<quint32>(val, reinterpret_cast<uchar *>(hdr.data() + idx * 4));
        };
        auto putF32 = [&](int idx, float val) {
            std::uint32_t u = 0;
            std::memcpy(&u, &val, sizeof(float));
            putU32(idx, u);
        };
        putF32(17, static_cast<float>(geom.sodMm));
        putF32(18, static_cast<float>(geom.sddMm));
        putF32(20, static_cast<float>(geom.voxelWidthMm));
        putF32(21, static_cast<float>(geom.pixelWidthMm));
        putU32(22, static_cast<std::uint32_t>(geom.detCols));
        putU32(23, static_cast<std::uint32_t>(geom.detRows));
        putU32(37, static_cast<std::uint32_t>(geom.totalFrames));
        putF32(48, 0.0f); // pitch = 0 -> ConeBeam
        putF32(49, 0.0f);
        putU32(51, static_cast<std::uint32_t>(geom.totalFrames));

        std::vector<float> raw(framePix);
        const float *src = attProj.data() + static_cast<std::size_t>(v) * framePix;
        for (int r = 0; r < geom.detRows; ++r) {
            const int dstRow = geom.verticalFlip ? (geom.detRows - 1 - r) : r;
            for (int c = 0; c < geom.detCols; ++c) {
                const float p = std::max(0.0f, src[static_cast<std::size_t>(r) * geom.detCols + c]);
                raw[static_cast<std::size_t>(dstRow) * geom.detCols + c] = i0 * std::exp(-p);
            }
        }
        QFile f(QDir(dir).filePath(QStringLiteral("proj_%1.rvct").arg(v, 4, 10, QLatin1Char('0'))));
        if (!f.open(QIODevice::WriteOnly)) return false;
        if (f.write(hdr) != 256) return false;
        const qint64 bytes = static_cast<qint64>(raw.size() * sizeof(float));
        if (f.write(reinterpret_cast<const char *>(raw.data()), bytes) != bytes) return false;
    }
    return true;
}

TEST(CtReconTest, LeapForwardProjectAndFull360CbctFdkClosedLoopAccuracy) {
    const auto ph = makeCylinderAndOffCenterSpherePhantom(120, 360.0, 48, 96);
    LeapReconBackend be;
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    ASSERT_EQ(fp.numAngles, 120);
    ASSERT_EQ(fp.detRows, 48);
    ASSERT_EQ(fp.detCols, 96);

    std::vector<float> rec;
    QString err, used;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        ph.geom, ph.roi, fp.projections, HardwareProfile::AutoMaximize, &rec, &used, &err))
        << err.toStdString();

    const int midZ = ph.nz / 2;
    const double sphereMean = sliceRegionMean(rec, ph.nx, ph.ny, midZ, ph.roi, ph.geom.voxelWidthMm,
                                              ph.offCxMm, ph.offCyMm, 0.0, 2.0);
    const double bgMean = sliceRegionMean(rec, ph.nx, ph.ny, midZ, ph.roi, ph.geom.voxelWidthMm,
                                          -5.0, 4.0, 0.0, 3.0);
    const double airMean = sliceRegionMean(rec, ph.nx, ph.ny, midZ, ph.roi, ph.geom.voxelWidthMm,
                                           0.0, 0.0, 16.0, 19.0);

    // Off-center sphere (0.06) vs background cylinder (0.02) vs air (0.0)
    EXPECT_NEAR(sphereMean, 0.06, 0.012);
    EXPECT_NEAR(bgMean, 0.02, 0.006);
    EXPECT_NEAR(airMean, 0.0, 0.005);
    EXPECT_GT(sphereMean - bgMean, 0.025);

    // Verify reconstructed high-intensity peak centroid matches off-center sphere (5, -3) mm
    double sumW = 0.0, cx = 0.0, cy = 0.0;
    const std::size_t base = static_cast<std::size_t>(midZ) * ph.nx * ph.ny;
    for (int iy = 0; iy < ph.ny; ++iy) {
        const double y = ph.roi.yMinMm + (static_cast<double>(iy) + 0.5) * ph.geom.voxelWidthMm;
        for (int ix = 0; ix < ph.nx; ++ix) {
            const double x = ph.roi.xMinMm + (static_cast<double>(ix) + 0.5) * ph.geom.voxelWidthMm;
            const float v = rec[base + static_cast<std::size_t>(iy) * ph.nx + ix];
            if (v > 0.04f) {
                sumW += v;
                cx += x * v;
                cy += y * v;
            }
        }
    }
    ASSERT_GT(sumW, 0.1);
    EXPECT_NEAR(cx / sumW, ph.offCxMm, 0.8);
    EXPECT_NEAR(cy / sumW, ph.offCyMm, 0.8);
}

TEST(CtReconTest, ParkerShortScanConsistencyWithFullScan) {
    const auto fullPh = makeCylinderAndOffCenterSpherePhantom(120, 360.0, 48, 96);
    const auto shortPh = makeCylinderAndOffCenterSpherePhantom(84, 225.0, 48, 96);

    LeapReconBackend be;
    const auto fpFull = be.forwardProjectVolume(fullPh.geom, fullPh.roi, fullPh.volZyx, HardwareProfile::AutoMaximize);
    const auto fpShort = be.forwardProjectVolume(shortPh.geom, shortPh.roi, shortPh.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fpFull.ok && fpShort.ok);

    std::vector<float> recFull, recShort;
    QString err;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        fullPh.geom, fullPh.roi, fpFull.projections, HardwareProfile::AutoMaximize, &recFull, nullptr, &err))
        << err.toStdString();
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        shortPh.geom, shortPh.roi, fpShort.projections, HardwareProfile::AutoMaximize, &recShort, nullptr, &err))
        << err.toStdString();

    const int midZ = fullPh.nz / 2;
    const double spFull = sliceRegionMean(recFull, fullPh.nx, fullPh.ny, midZ, fullPh.roi, 0.5,
                                          fullPh.offCxMm, fullPh.offCyMm, 0.0, 2.0);
    const double spShort = sliceRegionMean(recShort, shortPh.nx, shortPh.ny, midZ, shortPh.roi, 0.5,
                                           shortPh.offCxMm, shortPh.offCyMm, 0.0, 2.0);
    const double bgShort = sliceRegionMean(recShort, shortPh.nx, shortPh.ny, midZ, shortPh.roi, 0.5,
                                           -5.0, 4.0, 0.0, 3.0);
    EXPECT_NEAR(spShort, spFull, 0.012);
    EXPECT_NEAR(bgShort, 0.02, 0.008);
}

TEST(CtReconTest, OffsetDetectorHalfFanReconstructionNoSeamArtifact) {
    // Shift detector center by 18 px on an 84-col detector -> asymmetric Half-Fan covering full cylinder
    auto ph = makeCylinderAndOffCenterSpherePhantom(120, 360.0, 48, 84, -18.0, /*offsetScan=*/true);
    LeapReconBackend be;
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    std::vector<float> rec;
    QString err;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        ph.geom, ph.roi, fp.projections, HardwareProfile::AutoMaximize, &rec, nullptr, &err))
        << err.toStdString();

    const int midZ = ph.nz / 2;
    const double centerVal = sliceRegionMean(rec, ph.nx, ph.ny, midZ, ph.roi, 0.5, 0.0, 0.0, 0.0, 3.0);
    const double sphereVal = sliceRegionMean(rec, ph.nx, ph.ny, midZ, ph.roi, 0.5,
                                             ph.offCxMm, ph.offCyMm, 0.0, 2.0);
    EXPECT_NEAR(centerVal, 0.02, 0.008);
    EXPECT_NEAR(sphereVal, 0.06, 0.015);
}

TEST(CtReconTest, RingArtifactRemovalReducesConcentricRingVariance) {
    // Uniform cylinder phantom makes ring variance measurement exact
    auto ph = makeCylinderAndOffCenterSpherePhantom(120, 360.0, 36, 96);
    for (int iz = 0; iz < ph.nz; ++iz) {
        const double z = ph.roi.zMinMm + (static_cast<double>(iz) + 0.5) * ph.geom.voxelHeightMm;
        for (int iy = 0; iy < ph.ny; ++iy) {
            const double y = ph.roi.yMinMm + (static_cast<double>(iy) + 0.5) * ph.geom.voxelWidthMm;
            for (int ix = 0; ix < ph.nx; ++ix) {
                const double x = ph.roi.xMinMm + (static_cast<double>(ix) + 0.5) * ph.geom.voxelWidthMm;
                ph.volZyx[(static_cast<std::size_t>(iz) * ph.ny + iy) * ph.nx + ix] =
                    (std::hypot(x, y) <= 14.0 && std::abs(z) <= 6.5) ? 0.025f : 0.0f;
            }
        }
    }

    LeapReconBackend be;
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fp.ok);

    // Inject fixed-pattern bad detector columns across all views
    std::vector<float> striped = fp.projections;
    const std::size_t viewStride = static_cast<std::size_t>(ph.geom.detRows) * ph.geom.detCols;
    for (int v = 0; v < fp.numAngles; ++v) {
        for (int r = 0; r < ph.geom.detRows; ++r) {
            const std::size_t rowBase = static_cast<std::size_t>(v) * viewStride + static_cast<std::size_t>(r) * ph.geom.detCols;
            striped[rowBase + 38] += 0.08f;
            striped[rowBase + 54] -= 0.07f;
            striped[rowBase + 61] += 0.06f;
        }
    }

    std::vector<float> recRaw, recMedian, recLeapRr;
    QString err;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        ph.geom, ph.roi, striped, HardwareProfile::AutoMaximize, &recRaw, nullptr, &err));

    auto gMed = ph.geom;
    gMed.artifacts.ring.enabled = true;
    gMed.artifacts.ring.method = RingRemovalMethod::ProjectionStripeMedian;
    gMed.artifacts.ring.strength = 0.95;
    gMed.artifacts.ring.radiusPx = 9;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        gMed, ph.roi, striped, HardwareProfile::AutoMaximize, &recMedian, nullptr, &err));

    auto gLeap = ph.geom;
    gLeap.artifacts.ring.enabled = true;
    gLeap.artifacts.ring.method = RingRemovalMethod::LeapFastRing;
    gLeap.artifacts.ring.strength = 0.8;
    gLeap.artifacts.ring.iterations = 20;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        gLeap, ph.roi, striped, HardwareProfile::AutoMaximize, &recLeapRr, nullptr, &err));

    const int midZ = ph.nz / 2;
    const double stdRaw = sliceRegionStdDev(recRaw, ph.nx, ph.ny, midZ, ph.roi, 0.5, 2.0, 11.0);
    const double stdMed = sliceRegionStdDev(recMedian, ph.nx, ph.ny, midZ, ph.roi, 0.5, 2.0, 11.0);
    const double stdLeap = sliceRegionStdDev(recLeapRr, ph.nx, ph.ny, midZ, ph.roi, 0.5, 2.0, 11.0);
    EXPECT_LT(stdMed, stdRaw * 0.45);
    EXPECT_LT(stdLeap, stdRaw * 0.85);
}

TEST(CtReconTest, PolynomialBeamHardeningCorrectionReducesCupping) {
    auto ph = makeCylinderAndOffCenterSpherePhantom(120, 360.0, 36, 96);
    for (int iz = 0; iz < ph.nz; ++iz) {
        const double z = ph.roi.zMinMm + (static_cast<double>(iz) + 0.5) * ph.geom.voxelHeightMm;
        for (int iy = 0; iy < ph.ny; ++iy) {
            const double y = ph.roi.yMinMm + (static_cast<double>(iy) + 0.5) * ph.geom.voxelWidthMm;
            for (int ix = 0; ix < ph.nx; ++ix) {
                const double x = ph.roi.xMinMm + (static_cast<double>(ix) + 0.5) * ph.geom.voxelWidthMm;
                ph.volZyx[(static_cast<std::size_t>(iz) * ph.ny + iy) * ph.nx + ix] =
                    (std::hypot(x, y) <= 14.0 && std::abs(z) <= 6.5) ? 0.04f : 0.0f;
            }
        }
    }

    LeapReconBackend be;
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fp.ok);

    // Apply smooth concave polychromatic beam hardening:
    //   q(p) = (sqrt(1 + 4*a*p) - 1) / (2*a), whose exact polynomial inverse is p = q + a*q^2.
    constexpr float kHardeningA = 0.45f;
    std::vector<float> hardened = fp.projections;
    for (float &p : hardened) {
        const float pos = std::max(0.0f, p);
        p = (std::sqrt(1.0f + 4.0f * kHardeningA * pos) - 1.0f) / (2.0f * kHardeningA);
    }

    std::vector<float> recUncorr, recBhc;
    QString err;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        ph.geom, ph.roi, hardened, HardwareProfile::AutoMaximize, &recUncorr, nullptr, &err));

    auto gBhc = ph.geom;
    gBhc.artifacts.bhc.enabled = true;
    gBhc.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
    gBhc.artifacts.bhc.polyCoeffs[0] = 1.0;
    gBhc.artifacts.bhc.polyCoeffs[1] = static_cast<double>(kHardeningA);
    gBhc.artifacts.bhc.polyCoeffs[2] = 0.0;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(
        gBhc, ph.roi, hardened, HardwareProfile::AutoMaximize, &recBhc, nullptr, &err));

    const int midZ = ph.nz / 2;
    const double rimUncorr = sliceRegionMean(recUncorr, ph.nx, ph.ny, midZ, ph.roi, 0.5, 0.0, 0.0, 10.5, 13.0);
    const double ctrUncorr = sliceRegionMean(recUncorr, ph.nx, ph.ny, midZ, ph.roi, 0.5, 0.0, 0.0, 0.0, 3.5);
    const double cuppingUncorr = std::abs(rimUncorr - ctrUncorr);

    const double rimBhc = sliceRegionMean(recBhc, ph.nx, ph.ny, midZ, ph.roi, 0.5, 0.0, 0.0, 10.5, 13.0);
    const double ctrBhc = sliceRegionMean(recBhc, ph.nx, ph.ny, midZ, ph.roi, 0.5, 0.0, 0.0, 0.0, 3.5);
    const double cuppingBhc = std::abs(rimBhc - ctrBhc);

    EXPECT_GT(cuppingUncorr, 0.002);
    EXPECT_LT(cuppingBhc, cuppingUncorr * 0.35);
}

TEST(CtReconTest, TwoStageCbctCorCalibrationConvergesToTrueCenter) {
    constexpr double kTrueShiftPx = 5.0;
    const auto ph = makeCylinderAndOffCenterSpherePhantom(90, 360.0, 36, 96, kTrueShiftPx);
    LeapReconBackend be;
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(fp.ok);

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("proj"));
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fp.projections, 40000.0f));

    const auto info = scanReconDataset(projDir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    EXPECT_EQ(info.inferredModality, ReconModality::ConeBeam);

    auto geomWrong = info.detectedGeometry;
    geomWrong.uCorPx = 0.5 * static_cast<double>(geomWrong.detCols - 1); // Off by -5 px!
    geomWrong.darkFlat.airMode = AirFieldMode::FixedScalar;
    geomWrong.darkFlat.airFixedValue = 40000.0;
    geomWrong.darkFlat.perViewAirDriftNorm = false;

    DarkFlatCache dfCache;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(info, geomWrong, &dfCache, &err)) << err.toStdString();

    CorSearchOptions opts;
    opts.zMm = 0.0;
    opts.useProjectionCoarseInit = true;
    opts.manualCenterPx = geomWrong.uCorPx;
    opts.coarseHalfRangePx = 12.0;
    opts.coarseStepPx = 2.0;
    opts.fineHalfRangePx = 2.0;
    opts.fineStepPx = 0.5;
    opts.previewBinFactor = 1;

    const auto corRes = be.calibrateCor(
        info, geomWrong, ph.roi, dfCache.darkPixels, dfCache.airPixels, opts, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(corRes.ok) << corRes.errorText.toStdString();
    EXPECT_NEAR(corRes.bestCorPx, ph.geom.uCorPx, 1.0);
    EXPECT_FALSE(corRes.fineCandidates.empty());
}

TEST(CtReconTest, LeapCudaVsCpuNumericalParityWhenGpuPresent) {
    const auto caps = probeUnifiedHardwareCaps();
#ifdef CT_LEAP_CUDA
    if (caps.gpus.empty()) {
        GTEST_SKIP() << "No NVIDIA GPU detected on this host";
    }
    const auto ph = makeCylinderAndOffCenterSpherePhantom(60, 360.0, 32, 64);
    LeapReconBackend beGpu(/*forceCpu=*/false);
    LeapReconBackend beCpu(/*forceCpu=*/true);

    const auto fpGpu = beGpu.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::AutoMaximize);
    const auto fpCpu = beCpu.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpGpu.ok && fpCpu.ok);
    ASSERT_EQ(fpGpu.projections.size(), fpCpu.projections.size());

    double sqFp = 0.0;
    for (std::size_t i = 0; i < fpGpu.projections.size(); ++i) {
        const double d = static_cast<double>(fpGpu.projections[i]) - static_cast<double>(fpCpu.projections[i]);
        sqFp += d * d;
    }
    const double rmsFp = std::sqrt(sqFp / static_cast<double>(fpGpu.projections.size()));
    EXPECT_LT(rmsFp, 0.01);

    std::vector<float> volGpu, volCpu;
    QString err;
    ASSERT_TRUE(beGpu.reconstructVolumeFromProjections(
        ph.geom, ph.roi, fpGpu.projections, HardwareProfile::AutoMaximize, &volGpu, nullptr, &err));
    ASSERT_TRUE(beCpu.reconstructVolumeFromProjections(
        ph.geom, ph.roi, fpCpu.projections, HardwareProfile::CpuOnly, &volCpu, nullptr, &err));
    ASSERT_EQ(volGpu.size(), volCpu.size());

    double sqRec = 0.0;
    for (std::size_t i = 0; i < volGpu.size(); ++i) {
        const double d = static_cast<double>(volGpu[i]) - static_cast<double>(volCpu[i]);
        sqRec += d * d;
    }
    const double rmsRec = std::sqrt(sqRec / static_cast<double>(volGpu.size()));
    EXPECT_LT(rmsRec, 0.002);
#else
    GTEST_SKIP() << "Built in CPU-only mode (LEAP_GPU=None); CUDA vs CPU parity skipped";
#endif
}

TEST(CtReconTest, SafetyRegressionsResumeTruncatedTiffCacheLowRamAndUnavailable) {
    // 1) Explicit Unavailable boundaries (Vo multi-scale RAR, NativeKatsevich on Fan/CL, Helical MAR/iBHC)
    auto fanNative = createReconBackend(ReconModality::FanBeam, ReconBackendKind::NativeKatsevichCpu);
    auto clNative = createReconBackend(ReconModality::Laminography, ReconBackendKind::NativeKatsevichCpu);
    ReconDatasetInfo dummyInfo;
    ReconGeometry dummyGeom;
    ReconRoiBox dummyRoi;
    std::vector<float> dummyAir(16, 1.0f);
    EXPECT_TRUE(fanNative->reconstructSingleSlice(dummyInfo, dummyGeom, dummyRoi, {}, dummyAir, 0.0, HardwareProfile::CpuOnly)
                    .errorText.contains(QStringLiteral("Unavailable")));
    EXPECT_TRUE(clNative->reconstructSingleSlice(dummyInfo, dummyGeom, dummyRoi, {}, dummyAir, 0.0, HardwareProfile::CpuOnly)
                    .errorText.contains(QStringLiteral("Unavailable")));

    ArtifactPipelineOptions voArt;
    voArt.ring.enabled = true;
    voArt.ring.method = RingRemovalMethod::VoMultiScaleReserved;
    QString artErr;
    EXPECT_FALSE(validateArtifactPipelineOptions(voArt, &artErr));
    EXPECT_TRUE(artErr.contains(QStringLiteral("Unavailable")));

    ArtifactPipelineOptions helMarArt;
    helMarArt.mar.enabled = true;
    helMarArt.mar.method = MetalArtifactMethod::FsMar;
    EXPECT_FALSE(validateArtifactPipelineOptionsForModality(ReconModality::Helical, helMarArt, &artErr));
    EXPECT_TRUE(artErr.contains(QStringLiteral("Unavailable")));
    EXPECT_TRUE(validateArtifactPipelineOptionsForModality(ReconModality::ConeBeam, helMarArt, &artErr));

    // 2) Low-RAM & Float32 scheduling + readerThreads <= prefetchQueueDepth coupling
    HardwareCaps lowRam;
    lowRam.logicalCpuCores = 8;
    lowRam.totalRamBytes = 2ULL * 1024 * 1024 * 1024;
    lowRam.freeRamBytes = 512ULL * 1024 * 1024;
    ReconGeometry hugeGeom;
    hugeGeom.modality = ReconModality::ConeBeam;
    hugeGeom.detRows = 2048;
    hugeGeom.detCols = 2048;
    hugeGeom.totalFrames = 720;
    hugeGeom.voxelWidthMm = 0.05;
    hugeGeom.voxelHeightMm = 0.05;
    ReconRoiBox hugeRoi = {-50.0, 50.0, -50.0, 50.0, -40.0, 40.0};
    const auto lowSched = computeUnifiedHardwareSchedule(
        lowRam, hugeGeom, hugeRoi, HardwareProfile::AutoMaximize, {}, OutputBitDepth::Float32);
    EXPECT_TRUE(lowSched.memoryInsufficient);
    EXPECT_LE(lowSched.ioReaderThreads, lowSched.prefetchQueueDepth);

    // 3) End-to-end batch export + 1-byte TIFF truncation repair + resume signature rejection
    const auto ph = makeCylinderAndOffCenterSpherePhantom(36, 360.0, 24, 48);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok);

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("proj"));
    const QString outDir = tmp.filePath(QStringLiteral("out"));
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fp.projections, 40000.0f));

    const auto info = scanReconDataset(projDir);
    ASSERT_TRUE(info.valid);
    auto geom = info.detectedGeometry;
    geom.darkFlat.airMode = AirFieldMode::FixedScalar;
    geom.darkFlat.airFixedValue = 40000.0;
    geom.darkFlat.perViewAirDriftNorm = false;

    // Dark/Flat size mismatch guard
    QString guardErr;
    EXPECT_FALSE(validateDarkFlatFields(geom, std::vector<float>(5, 0.0f),
                                        std::vector<float>(geom.detRows * geom.detCols, 40000.0f), &guardErr));

    // Cache invalidation on fixed dark scalar change
    DarkFlatCache cache;
    bool recomputed = false;
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &cache, &guardErr, &recomputed));
    EXPECT_TRUE(recomputed);
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &cache, &guardErr, &recomputed));
    EXPECT_FALSE(recomputed);
    geom.darkFlat.darkMode = DarkFieldMode::FixedScalar;
    geom.darkFlat.darkFixedValue = 100.0;
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &cache, &guardErr, &recomputed));
    EXPECT_TRUE(recomputed);
    geom.darkFlat.darkMode = DarkFieldMode::None;
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &cache, &guardErr, &recomputed));

    ReconRoiBox smallRoi = {-10.0, 10.0, -10.0, 10.0, -1.0, 1.0}; // 4 slices
    ReconExportOptions exp;
    exp.outputDir = outDir;
    exp.bitDepth = OutputBitDepth::UInt16;
    exp.autoEstimateWindow = false;
    exp.floatMin = 0.0f;
    exp.floatMax = 0.08f;
    exp.skipExistingSlabs = true;
    exp.backend = ReconBackendKind::LeapCpu;

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    const auto batch1 = be.reconstructVolumeBatch(
        info, geom, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(batch1.ok) << batch1.errorText.toStdString();
    EXPECT_EQ(batch1.slicesWritten, batch1.totalSlices);

    // Truncate slice 0 by 1 byte -> resume must detect corruption and rewrite slab 0 while skipping slab 1!
    const QString s0 = QDir(outDir).filePath(QStringLiteral("slice_00000.tiff"));
    const qint64 origSize = QFileInfo(s0).size();
    {
        QFile f(s0);
        ASSERT_TRUE(f.open(QIODevice::ReadWrite));
        ASSERT_TRUE(f.resize(origSize - 1));
    }
    EXPECT_FALSE(ct::helical::validateExistingSliceTiff(s0, smallRoi.nx(geom.voxelWidthMm),
                                                        smallRoi.ny(geom.voxelWidthMm), exp.bitDepth));

    const auto batch2 = be.reconstructVolumeBatch(
        info, geom, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(batch2.ok) << batch2.errorText.toStdString();
    EXPECT_EQ(batch2.slicesWritten, 2);
    EXPECT_EQ(batch2.slicesSkipped, batch2.totalSlices - 2);
    EXPECT_EQ(QFileInfo(s0).size(), origSize);

    // Mutate artifact config -> resume MUST fail WITHOUT altering recon_metadata.json!
    const QString metaPath = QDir(outDir).filePath(QStringLiteral("recon_metadata.json"));
    QFile mf(metaPath);
    ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
    const QByteArray metaBefore = mf.readAll();
    mf.close();

    auto geomChanged = geom;
    geomChanged.artifacts.bhc.enabled = true;
    geomChanged.artifacts.bhc.polyCoeffs[1] = 0.25;
    const auto batchReject = be.reconstructVolumeBatch(
        info, geomChanged, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(batchReject.ok);
    EXPECT_TRUE(batchReject.errorText.contains(QStringLiteral("Resume rejected")));

    QFile mfAfter(metaPath);
    ASSERT_TRUE(mfAfter.open(QIODevice::ReadOnly));
    EXPECT_EQ(mfAfter.readAll(), metaBefore);
}

TEST(CtReconTest, OfflineResumeDetectsSameNameProjectionReplacementAndMiddleFrameChange) {
    auto readAll = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };

    const auto ph = makeCylinderAndOffCenterSpherePhantom(36, 360.0, 24, 48);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fpA = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpA.ok) << fpA.errorText.toStdString();

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("proj"));
    const QString outDirA = tmp.filePath(QStringLiteral("out_a"));
    const QString outDirB = tmp.filePath(QStringLiteral("out_b"));
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));

    const auto infoA = scanReconDataset(projDir);
    ASSERT_TRUE(infoA.valid);
    auto geom = infoA.detectedGeometry;
    geom.darkFlat.airMode = AirFieldMode::FixedScalar;
    geom.darkFlat.airFixedValue = 40000.0;
    geom.darkFlat.perViewAirDriftNorm = false;

    DarkFlatCache cache;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(infoA, geom, &cache, &err)) << err.toStdString();

    const ReconRoiBox smallRoi = {-10.0, 10.0, -10.0, 10.0, -1.0, 1.0}; // 4 U16 slices, slabNz=2
    ReconExportOptions exp;
    exp.outputDir = outDirA;
    exp.bitDepth = OutputBitDepth::UInt16;
    exp.autoEstimateWindow = false;
    exp.floatMin = 0.0f;
    exp.floatMax = 0.08f;
    exp.skipExistingSlabs = true;
    exp.backend = ReconBackendKind::LeapCpu;

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    // 1) Complete A with skipExistingSlabs=true
    const auto resA = be.reconstructVolumeBatch(
        infoA, geom, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resA.ok) << resA.errorText.toStdString();
    ASSERT_EQ(resA.totalSlices, 4);
    ASSERT_EQ(resA.slicesWritten, 4);
    ASSERT_EQ(resA.slicesSkipped, 0);

    const QByteArray sliceA0 = readAll(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff")));
    const QByteArray sliceA2 = readAll(QDir(outDirA).filePath(QStringLiteral("slice_00002.tiff")));
    const QByteArray metaA = readAll(QDir(outDirA).filePath(QStringLiteral("recon_metadata.json")));
    ASSERT_FALSE(sliceA0.isEmpty());
    ASSERT_FALSE(sliceA2.isEmpty());
    ASSERT_FALSE(metaA.isEmpty());

    // 2) Same input + partial missing slice (delete slice_00000.tiff) -> skips intact slab 1, rewrites slab 0 cleanly
    ASSERT_TRUE(QFile::remove(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff"))));
    const auto resASameResume = be.reconstructVolumeBatch(
        infoA, geom, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resASameResume.ok) << resASameResume.errorText.toStdString();
    EXPECT_EQ(resASameResume.slicesWritten, 2);
    EXPECT_EQ(resASameResume.slicesSkipped, 2);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff"))), sliceA0);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00002.tiff"))), sliceA2);

    // 3) Same-name replacement B: multiply all attenuation projections by 0.5x, write back to SAME projDir & rescan
    std::vector<float> projB = fpA.projections;
    for (float &v : projB) v *= 0.5f;
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
    const auto infoB = scanReconDataset(projDir);
    ASSERT_TRUE(infoB.valid);

    // Build clean B reference in outDirB and confirm slice 2 differs from A
    ReconExportOptions expB = exp;
    expB.outputDir = outDirB;
    const auto resBClean = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expB, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resBClean.ok) << resBClean.errorText.toStdString();
    const QByteArray sliceB0 = readAll(QDir(outDirB).filePath(QStringLiteral("slice_00000.tiff")));
    const QByteArray sliceB1 = readAll(QDir(outDirB).filePath(QStringLiteral("slice_00001.tiff")));
    const QByteArray sliceB2 = readAll(QDir(outDirB).filePath(QStringLiteral("slice_00002.tiff")));
    const QByteArray sliceB3 = readAll(QDir(outDirB).filePath(QStringLiteral("slice_00003.tiff")));
    ASSERT_NE(sliceB2, sliceA2);

    // Delete slice_00000.tiff from outDirA and attempt skipExistingSlabs=true resume of B into outDirA -> MUST REJECT!
    ASSERT_TRUE(QFile::remove(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff"))));
    const QByteArray metaABeforeReject = readAll(QDir(outDirA).filePath(QStringLiteral("recon_metadata.json")));
    const auto resBMixReject = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, exp, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resBMixReject.ok);
    EXPECT_TRUE(resBMixReject.errorText.contains(QStringLiteral("Resume rejected")));
    // Rejection MUST preserve original metadata and existing intact slices untouched!
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("recon_metadata.json"))), metaABeforeReject);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00002.tiff"))), sliceA2);
    EXPECT_FALSE(QFileInfo::exists(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff"))));

    // Full clean recompute of B into outDirA (skipExistingSlabs=false) matches clean B slice-by-slice
    ReconExportOptions expBFull = exp;
    expBFull.skipExistingSlabs = false;
    const auto resBFull = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBFull, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resBFull.ok) << resBFull.errorText.toStdString();
    EXPECT_EQ(resBFull.slicesWritten, 4);
    EXPECT_EQ(resBFull.slicesSkipped, 0);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00000.tiff"))), sliceB0);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00001.tiff"))), sliceB1);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00002.tiff"))), sliceB2);
    EXPECT_EQ(readAll(QDir(outDirA).filePath(QStringLiteral("slice_00003.tiff"))), sliceB3);

    // 4) Modify ONLY a single middle frame (#18 of 36) -> resume into outDirB MUST REJECT and preserve original files!
    const std::size_t framePixels = static_cast<std::size_t>(ph.geom.detRows) * static_cast<std::size_t>(ph.geom.detCols);
    std::vector<float> projMid = projB;
    for (std::size_t k = 0; k < framePixels; ++k) {
        projMid[18 * framePixels + k] *= 0.5f;
    }
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projMid, 40000.0f));
    const auto infoMid = scanReconDataset(projDir);
    ASSERT_TRUE(infoMid.valid);
    const QByteArray metaBBefore = readAll(QDir(outDirB).filePath(QStringLiteral("recon_metadata.json")));
    ASSERT_TRUE(QFile::remove(QDir(outDirB).filePath(QStringLiteral("slice_00000.tiff"))));
    const auto resMidReject = be.reconstructVolumeBatch(
        infoMid, geom, smallRoi, cache.darkPixels, cache.airPixels, expB, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resMidReject.ok);
    EXPECT_TRUE(resMidReject.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(QDir(outDirB).filePath(QStringLiteral("recon_metadata.json"))), metaBBefore);
    EXPECT_EQ(readAll(QDir(outDirB).filePath(QStringLiteral("slice_00002.tiff"))), sliceB2);

    // 5) Legacy recon_metadata.json missing projectionContentDigest -> MUST REJECT even on unchanged input!
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
    const auto infoBRestored = scanReconDataset(projDir);
    ASSERT_TRUE(infoBRestored.valid);
    {
        const QString mp = QDir(outDirB).filePath(QStringLiteral("recon_metadata.json"));
        QJsonObject legacyObj = QJsonDocument::fromJson(readAll(mp)).object();
        legacyObj.remove(QStringLiteral("projectionContentDigest"));
        legacyObj.insert(QStringLiteral("schemaVersion"), 3);
        QFile f(mp);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write(QJsonDocument(legacyObj).toJson(QJsonDocument::Indented));
    }
    const QByteArray legacyMetaBytes = readAll(QDir(outDirB).filePath(QStringLiteral("recon_metadata.json")));
    const auto resLegacyReject = be.reconstructVolumeBatch(
        infoBRestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expB, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resLegacyReject.ok);
    EXPECT_TRUE(resLegacyReject.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(QDir(outDirB).filePath(QStringLiteral("recon_metadata.json"))), legacyMetaBytes);
}

TEST(CtReconTest, OfflineOverwriteCancelWriteFailureAndNoMetadataResumeLedger) {
    const auto ph = makeCylinderAndOffCenterSpherePhantom(36, 360.0, 24, 48);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fpA = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpA.ok) << fpA.errorText.toStdString();

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("proj_rvct"));
    const QString outDirD = tmp.filePath(QStringLiteral("out_D"));
    const QString outDirBRef = tmp.filePath(QStringLiteral("out_B_ref"));
    const QString outDirWF = tmp.filePath(QStringLiteral("out_write_fail"));
    const QString outDirNoMeta = tmp.filePath(QStringLiteral("out_no_meta"));

    auto readAll = [](const QString &path) -> QByteArray {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto slicePath = [](const QString &dir, int idx) {
        return QDir(dir).filePath(QStringLiteral("slice_%1.tiff").arg(idx, 5, 10, QLatin1Char('0')));
    };

    // Build A and B (0.5x attenuation) with identical filenames, geometry, and fixed dark/air
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
    const ReconDatasetInfo infoA = scanReconDataset(projDir);
    ASSERT_TRUE(infoA.valid);

    ReconGeometry geom = infoA.detectedGeometry;
    geom.darkFlat.darkMode = DarkFieldMode::FixedScalar;
    geom.darkFlat.darkFixedValue = 0.0;
    geom.darkFlat.airMode = AirFieldMode::FixedScalar;
    geom.darkFlat.airFixedValue = 40000.0;
    geom.darkFlat.perViewAirDriftNorm = false;

    DarkFlatCache cache;
    ASSERT_TRUE(ensureDarkFlatFields(infoA, geom, &cache));

    const ReconRoiBox smallRoi = {-10.0, 10.0, -10.0, 10.0, -1.0, 1.0}; // 4 U16 slices, slabNz=2

    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2; // 2 slabs x 2 slices

    ReconExportOptions expA;
    expA.outputDir = outDirD;
    expA.bitDepth = OutputBitDepth::UInt16;
    expA.autoEstimateWindow = false;
    expA.floatMin = 0.0f;
    expA.floatMax = 0.08f;
    expA.skipExistingSlabs = true;
    expA.writeMetadataJson = true;
    expA.backend = ReconBackendKind::LeapCpu;

    // 1) Complete A in D (4 slices)
    const auto resA = be.reconstructVolumeBatch(
        infoA, geom, smallRoi, cache.darkPixels, cache.airPixels, expA, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resA.ok) << resA.errorText.toStdString();
    ASSERT_EQ(resA.slicesWritten, 4);
    const QByteArray sliceA2 = readAll(slicePath(outDirD, 2));
    ASSERT_FALSE(sliceA2.isEmpty());

    // Overwrite projections in-place with B (0.5x attenuation) and build clean B reference in empty dir
    std::vector<float> projB = fpA.projections;
    for (float &v : projB) v *= 0.5f;
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
    const ReconDatasetInfo infoB = scanReconDataset(projDir);
    ASSERT_TRUE(infoB.valid);

    ReconExportOptions expBRef = expA;
    expBRef.outputDir = outDirBRef;
    expBRef.skipExistingSlabs = false;
    const auto resBRef = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBRef, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resBRef.ok) << resBRef.errorText.toStdString();
    std::vector<QByteArray> refB(4);
    for (int z = 0; z < 4; ++z) {
        refB[static_cast<std::size_t>(z)] = readAll(slicePath(outDirBRef, z));
        ASSERT_FALSE(refB[static_cast<std::size_t>(z)].isEmpty());
    }
    ASSERT_NE(refB[2], sliceA2);

    // 2) Exact review repro: overwrite B into D with skipExistingSlabs=false, writeMetadataJson=true,
    //    cancel when progressCb reports completedSlabs == 1 -> slices 0..1 are B, slices 2..3 are STILL A!
    ReconExportOptions expBOverwrite = expA;
    expBOverwrite.skipExistingSlabs = false;
    expBOverwrite.writeMetadataJson = true;
    std::atomic<bool> cancelAtSlab1{false};
    const auto resBCancel = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBOverwrite, HardwareProfile::CpuOnly, ov,
        &cancelAtSlab1, [&](const ReconProgress &pr) {
            if (pr.completedSlabs >= 1) cancelAtSlab1.store(true);
        });
    EXPECT_FALSE(resBCancel.ok);
    EXPECT_TRUE(resBCancel.canceled);
    EXPECT_EQ(resBCancel.slicesWritten, 2);
    EXPECT_EQ(readAll(slicePath(outDirD, 0)), refB[0]);
    EXPECT_EQ(readAll(slicePath(outDirD, 2)), sliceA2); // Old A slice still sits on disk!

    // Resume B into D with skipExistingSlabs=true -> MUST skip only committed slab 0 and recompute slab 1!
    ReconExportOptions expBResume = expA;
    expBResume.skipExistingSlabs = true;
    const auto resBResume = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBResume, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resBResume.ok) << resBResume.errorText.toStdString();
    EXPECT_EQ(resBResume.slicesSkipped, 2);
    EXPECT_EQ(resBResume.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirD, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 3) Same-size slice swap on an already-committed slice (replace slice_00000.tiff with refB[2]) ->
    //    ledger SHA-256 mismatch catches it and recomputes slab 0!
    {
        QFile f(slicePath(outDirD, 0));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(refB[2]), refB[2].size());
    }
    const auto resSwapHeal = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBResume, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resSwapHeal.ok) << resSwapHeal.errorText.toStdString();
    EXPECT_EQ(resSwapHeal.slicesSkipped, 2);
    EXPECT_EQ(resSwapHeal.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirD, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 4) Write failure mid-slab: place directory at slice_00003.tiff so slab 0 commits and slab 1 fails ->
    //    slab 1 is NOT committed; removing blocking dir and resuming recomputes slab 1 cleanly!
    ASSERT_TRUE(QDir().mkpath(outDirWF));
    const QString blockerDir = slicePath(outDirWF, 3);
    ASSERT_TRUE(QDir().mkpath(blockerDir));
    ReconExportOptions expWF = expBOverwrite;
    expWF.outputDir = outDirWF;
    const auto resWF = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expWF, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resWF.ok);
    EXPECT_EQ(resWF.slicesWritten, 2);
    ASSERT_TRUE(QDir(blockerDir).removeRecursively());
    // Leave stale slice_00002.tiff from A in place to prove uncommitted slab 1 is NOT trusted!
    {
        QFile f(slicePath(outDirWF, 2));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(sliceA2), sliceA2.size());
    }
    ReconExportOptions expWFResume = expWF;
    expWFResume.skipExistingSlabs = true;
    const auto resWFResume = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expWFResume, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resWFResume.ok) << resWFResume.errorText.toStdString();
    EXPECT_EQ(resWFResume.slicesSkipped, 2);
    EXPECT_EQ(resWFResume.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outDirWF, z)), refB[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 5) Overwrite with writeMetadataJson=false in a dir containing old recon_metadata.json ->
    //    must invalidate stale metadata so later skipExistingSlabs=true rejects instead of trusting stale meta!
    ReconExportOptions expNoMetaSeed = expBRef;
    expNoMetaSeed.outputDir = outDirNoMeta;
    ASSERT_TRUE(be.reconstructVolumeBatch(
                    infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expNoMetaSeed, HardwareProfile::CpuOnly, ov)
                    .ok);
    const QString noMetaJsonPath = QDir(outDirNoMeta).filePath(QStringLiteral("recon_metadata.json"));
    ASSERT_TRUE(QFileInfo::exists(noMetaJsonPath));

    ReconExportOptions expNoMetaOver = expNoMetaSeed;
    expNoMetaOver.skipExistingSlabs = false;
    expNoMetaOver.writeMetadataJson = false;
    std::atomic<bool> cancelNoMeta{false};
    const auto resNoMetaOver = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expNoMetaOver, HardwareProfile::CpuOnly, ov,
        &cancelNoMeta, [&](const ReconProgress &pr) {
            if (pr.completedSlabs >= 1) cancelNoMeta.store(true);
        });
    EXPECT_TRUE(resNoMetaOver.canceled);
    EXPECT_FALSE(QFileInfo::exists(noMetaJsonPath));

    ReconExportOptions expNoMetaResume = expNoMetaSeed;
    expNoMetaResume.skipExistingSlabs = true;
    const QByteArray slice0BeforeReject = readAll(slicePath(outDirNoMeta, 0));
    const auto resNoMetaReject = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expNoMetaResume, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resNoMetaReject.ok);
    EXPECT_TRUE(resNoMetaReject.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(slicePath(outDirNoMeta, 0)), slice0BeforeReject);

    // 6) Metadata missing committedSlices / runGeneration (legacy v4) -> MUST reject & preserve files!
    {
        const QString mp = QDir(outDirD).filePath(QStringLiteral("recon_metadata.json"));
        QJsonObject legacyObj = QJsonDocument::fromJson(readAll(mp)).object();
        legacyObj.remove(QStringLiteral("committedSlices"));
        legacyObj.remove(QStringLiteral("runGeneration"));
        legacyObj.insert(QStringLiteral("schemaVersion"), 4);
        QFile f(mp);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(legacyObj).toJson(QJsonDocument::Indented));
    }
    const QByteArray legacyV4Bytes = readAll(QDir(outDirD).filePath(QStringLiteral("recon_metadata.json")));
    const auto resLegacyV4Reject = be.reconstructVolumeBatch(
        infoB, geom, smallRoi, cache.darkPixels, cache.airPixels, expBResume, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resLegacyV4Reject.ok);
    EXPECT_TRUE(resLegacyV4Reject.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(QDir(outDirD).filePath(QStringLiteral("recon_metadata.json"))), legacyV4Bytes);
}

TEST(CtReconTest, OfflineMidRunInputOverwriteAndAutoWindowTamperGuards) {
    const auto ph = makeCylinderAndOffCenterSpherePhantom(36, 360.0, 24, 48);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fpA = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpA.ok) << fpA.errorText.toStdString();
    std::vector<float> projB = fpA.projections;
    for (float &v : projB) v *= 0.5f;

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("proj_mid"));
    const QString outARef = tmp.filePath(QStringLiteral("out_a_ref"));
    const QString outBRef = tmp.filePath(QStringLiteral("out_b_ref"));
    const QString outMid = tmp.filePath(QStringLiteral("out_mid"));
    const QString outCtrl = tmp.filePath(QStringLiteral("out_ctrl"));
    const QString outAuto = tmp.filePath(QStringLiteral("out_auto"));

    auto readAll = [](const QString &path) -> QByteArray {
        QFile f(path);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto slicePath = [](const QString &dir, int idx) {
        return QDir(dir).filePath(QStringLiteral("slice_%1.tiff").arg(idx, 5, 10, QLatin1Char('0')));
    };

    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
    const ReconDatasetInfo infoA = scanReconDataset(projDir);
    ASSERT_TRUE(infoA.valid);

    ReconGeometry geom = infoA.detectedGeometry;
    geom.darkFlat.darkMode = DarkFieldMode::FixedScalar;
    geom.darkFlat.darkFixedValue = 0.0;
    geom.darkFlat.airMode = AirFieldMode::FixedScalar;
    geom.darkFlat.airFixedValue = 40000.0;
    geom.darkFlat.perViewAirDriftNorm = false;

    DarkFlatCache cache;
    ASSERT_TRUE(ensureDarkFlatFields(infoA, geom, &cache));

    const ReconRoiBox smallRoi = {-10.0, 10.0, -10.0, 10.0, -1.0, 1.0}; // 4 U16 slices, slabNz=2
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    ReconExportOptions expBase;
    expBase.bitDepth = OutputBitDepth::UInt16;
    expBase.autoEstimateWindow = false;
    expBase.floatMin = 0.0f;
    expBase.floatMax = 0.08f;
    expBase.skipExistingSlabs = false;
    expBase.writeMetadataJson = true;
    expBase.backend = ReconBackendKind::LeapCpu;

    // Build clean A and B references
    ReconExportOptions expARef = expBase;
    expARef.outputDir = outARef;
    ASSERT_TRUE(be.reconstructVolumeBatch(infoA, geom, smallRoi, cache.darkPixels, cache.airPixels,
                                          expARef, HardwareProfile::CpuOnly, ov).ok);
    std::vector<QByteArray> refA(4);
    for (int z = 0; z < 4; ++z) refA[static_cast<std::size_t>(z)] = readAll(slicePath(outARef, z));

    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
    const ReconDatasetInfo infoB = scanReconDataset(projDir);
    ASSERT_TRUE(infoB.valid);
    ReconExportOptions expBRef = expBase;
    expBRef.outputDir = outBRef;
    ASSERT_TRUE(be.reconstructVolumeBatch(infoB, geom, smallRoi, cache.darkPixels, cache.airPixels,
                                          expBRef, HardwareProfile::CpuOnly, ov).ok);
    ASSERT_NE(readAll(slicePath(outBRef, 2)), refA[2]);

    // 1) P1 exact repro: start A in empty outMid; at completedSlabs == 1 overwrite projDir with B (no cancel!) ->
    //    MUST detect mid-run input mutation, abort without committing slab 1, and restoring A + resume gives 4/4 == A!
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
    const ReconDatasetInfo infoA2 = scanReconDataset(projDir);
    ASSERT_TRUE(infoA2.valid);
    ReconExportOptions expMid = expBase;
    expMid.outputDir = outMid;
    bool overwrote = false;
    const auto resMid = be.reconstructVolumeBatch(
        infoA2, geom, smallRoi, cache.darkPixels, cache.airPixels, expMid, HardwareProfile::CpuOnly, ov,
        nullptr, [&](const ReconProgress &pr) {
            if (!overwrote && pr.completedSlabs >= 1) {
                overwrote = true;
                EXPECT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
            }
        });
    ASSERT_TRUE(overwrote);
    EXPECT_FALSE(resMid.ok);
    EXPECT_TRUE(resMid.errorText.contains(QStringLiteral("Input projection changed")));
    EXPECT_EQ(resMid.slicesWritten, 2);

    // Restore A and resume -> MUST skip only committed slab 0 (2 slices) and compute slab 1 (2 slices), 4/4 == refA!
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
    const ReconDatasetInfo infoARestored = scanReconDataset(projDir);
    ASSERT_TRUE(infoARestored.valid);
    ReconExportOptions expMidRes = expMid;
    expMidRes.skipExistingSlabs = true;
    const auto resMidRes = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expMidRes, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resMidRes.ok) << resMidRes.errorText.toStdString();
    EXPECT_EQ(resMidRes.slicesSkipped, 2);
    EXPECT_EQ(resMidRes.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outMid, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // Control group: rewriting identical A bytes at completedSlabs == 1 succeeds cleanly with 4/4 == refA!
    ReconExportOptions expCtrl = expBase;
    expCtrl.outputDir = outCtrl;
    bool rewroteA = false;
    const auto resCtrl = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expCtrl, HardwareProfile::CpuOnly, ov,
        nullptr, [&](const ReconProgress &pr) {
            if (!rewroteA && pr.completedSlabs >= 1) {
                rewroteA = true;
                EXPECT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
            }
        });
    ASSERT_TRUE(rewroteA);
    ASSERT_TRUE(resCtrl.ok) << resCtrl.errorText.toStdString();
    EXPECT_EQ(resCtrl.slicesWritten, 4);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outCtrl, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 2) P2 exact repro: autoEstimateWindow=true -> tamper floatMax x2 in recon_metadata.json & delete slice_00003.tiff ->
    //    MUST reject resume & preserve files; restoring unchanged values via JSON re-serialize resumes cleanly (4/4 == autoRef)!
    ReconExportOptions expAuto = expBase;
    expAuto.outputDir = outAuto;
    expAuto.autoEstimateWindow = true;
    expAuto.skipExistingSlabs = true;
    const auto resAutoBase = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expAuto, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoBase.ok) << resAutoBase.errorText.toStdString();
    std::vector<QByteArray> autoRef(4);
    for (int z = 0; z < 4; ++z) autoRef[static_cast<std::size_t>(z)] = readAll(slicePath(outAuto, z));

    const QString autoMetaPath = QDir(outAuto).filePath(QStringLiteral("recon_metadata.json"));
    const QJsonObject origAutoObj = QJsonDocument::fromJson(readAll(autoMetaPath)).object();
    ASSERT_GT(origAutoObj.value(QStringLiteral("floatMax")).toDouble(0.0), 0.0);

    // Double floatMax and delete slice_00003.tiff
    QJsonObject tamperedObj = origAutoObj;
    tamperedObj.insert(QStringLiteral("floatMax"), origAutoObj.value(QStringLiteral("floatMax")).toDouble() * 2.0);
    {
        QFile f(autoMetaPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(tamperedObj).toJson(QJsonDocument::Indented));
    }
    const QByteArray tamperedMetaBytes = readAll(autoMetaPath);
    ASSERT_TRUE(QFile::remove(slicePath(outAuto, 3)));

    const auto resAutoTamper = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expAuto, HardwareProfile::CpuOnly, ov);
    EXPECT_FALSE(resAutoTamper.ok);
    EXPECT_TRUE(resAutoTamper.errorText.contains(QStringLiteral("Resume rejected")));
    EXPECT_EQ(readAll(autoMetaPath), tamperedMetaBytes);
    EXPECT_EQ(readAll(slicePath(outAuto, 0)), autoRef[0]);
    EXPECT_FALSE(QFileInfo::exists(slicePath(outAuto, 3)));

    // Control group: rewrite original JSON values unchanged -> resumes cleanly & matches autoRef byte-for-byte!
    {
        QFile f(autoMetaPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(origAutoObj).toJson(QJsonDocument::Indented));
    }
    const auto resAutoCtrl = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expAuto, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoCtrl.ok) << resAutoCtrl.errorText.toStdString();
    EXPECT_EQ(resAutoCtrl.slicesSkipped, 2);
    EXPECT_EQ(resAutoCtrl.slicesWritten, 2);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outAuto, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 3) P1 auto-window overwrite exact repro: overwrite projections with B at first "Auto-estimating" callback ->
    //    first run aborts before writing any reusable metadata/window (slicesWritten=0); restoring A and resuming
    //    in the SAME dir must yield exact A floatMax and 4/4 slices byte-identical to autoRef!
    const float refAutoFMax = resAutoBase.usedFloatMax;
    const QString outAutoMid = tmp.filePath(QStringLiteral("out_auto_mid"));
    ReconExportOptions expAutoMid = expAuto;
    expAutoMid.outputDir = outAutoMid;
    bool overwroteAtAuto = false;
    const auto resAutoMidFail = be.reconstructVolumeBatch(
        infoARestored, geom, smallRoi, cache.darkPixels, cache.airPixels, expAutoMid, HardwareProfile::CpuOnly, ov,
        nullptr, [&](const ReconProgress &pr) {
            if (!overwroteAtAuto && pr.stageText.contains(QStringLiteral("Auto-estimating"))) {
                overwroteAtAuto = true;
                EXPECT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, projB, 40000.0f));
            }
        });
    ASSERT_TRUE(overwroteAtAuto);
    EXPECT_FALSE(resAutoMidFail.ok);
    EXPECT_TRUE(resAutoMidFail.errorText.contains(QStringLiteral("Input projection changed")));
    EXPECT_EQ(resAutoMidFail.slicesWritten, 0);
    EXPECT_FALSE(QFileInfo::exists(QDir(outAutoMid).filePath(QStringLiteral("recon_metadata.json"))));

    // Restore A and resume in the SAME directory -> MUST match clean A window and 4/4 slices!
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
    const ReconDatasetInfo infoARestored2 = scanReconDataset(projDir);
    ASSERT_TRUE(infoARestored2.valid);
    const auto resAutoMidResume = be.reconstructVolumeBatch(
        infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expAutoMid, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resAutoMidResume.ok) << resAutoMidResume.errorText.toStdString();
    EXPECT_EQ(resAutoMidResume.slicesSkipped, 0);
    EXPECT_EQ(resAutoMidResume.slicesWritten, 4);
    EXPECT_NEAR(resAutoMidResume.usedFloatMax, refAutoFMax, 1e-6f);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outAutoMid, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // Control group: rewriting identical A bytes at "Auto-estimating" succeeds directly with 4/4 == autoRef!
    const QString outAutoCtrl2 = tmp.filePath(QStringLiteral("out_auto_ctrl2"));
    ReconExportOptions expAutoCtrl2 = expAuto;
    expAutoCtrl2.outputDir = outAutoCtrl2;
    bool rewroteAtAuto = false;
    const auto resAutoCtrl2 = be.reconstructVolumeBatch(
        infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expAutoCtrl2, HardwareProfile::CpuOnly, ov,
        nullptr, [&](const ReconProgress &pr) {
            if (!rewroteAtAuto && pr.stageText.contains(QStringLiteral("Auto-estimating"))) {
                rewroteAtAuto = true;
                EXPECT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fpA.projections, 40000.0f));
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
        staleEmpty.insert(QStringLiteral("floatMax"), static_cast<double>(refAutoFMax * 0.5f));
        ct::helical::OfflineSlabLedger emptyLed;
        emptyLed.runGeneration = ct::helical::generateOfflineRunGeneration();
        ct::helical::writeOfflineSlabLedgerToJson(&staleEmpty, emptyLed);
        ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(
            QDir(outEmptyLedger).filePath(QStringLiteral("recon_metadata.json")), staleEmpty));
    }
    ReconExportOptions expEmptyLed = expAuto;
    expEmptyLed.outputDir = outEmptyLedger;
    const auto resEmptyLed = be.reconstructVolumeBatch(
        infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expEmptyLed, HardwareProfile::CpuOnly, ov);
    ASSERT_TRUE(resEmptyLed.ok) << resEmptyLed.errorText.toStdString();
    EXPECT_NEAR(resEmptyLed.usedFloatMax, refAutoFMax, 1e-6f);
    for (int z = 0; z < 4; ++z) {
        EXPECT_EQ(readAll(slicePath(outEmptyLedger, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
    }

    // 5) Cross-version legacy non-empty auto-window regressions (simulating f5549a46 dirs without
    //    autoWindowVerificationVersion):
    //    (a) Legacy 2-slice AND 4-slice poisoned auto-window (wrong floatMax = 0.5x, valid V1 seal) -> REJECT & preserve!
    //    (b) Forging autoWindowVerificationVersion=1 onto a V1-sealed poisoned dir -> REJECT by seal mismatch!
    //    (c) Normal legacy 2-slice auto-window (true A window, V1 seal) -> SUCCEEDS & matches autoRef 4/4!
    //    (d) Legacy fixed-window 2-slice directory (V1 seal) -> SUCCEEDS with zero forced migration!
    auto buildLegacyPoisonedAutoDir = [&](const QString &dirPath, int writtenSlices) {
        ASSERT_TRUE(QDir().mkpath(dirPath));
        // Generate real slices using wrong floatMax = 0.5 * refAutoFMax (matching legacy f5549a46 resume)
        ReconExportOptions expWrong = expBase;
        expWrong.outputDir = dirPath;
        expWrong.autoEstimateWindow = false;
        expWrong.floatMin = 0.0f;
        expWrong.floatMax = refAutoFMax * 0.5f;
        expWrong.skipExistingSlabs = false;
        std::atomic<bool> cancelFlag{false};
        const auto r = be.reconstructVolumeBatch(
            infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expWrong, HardwareProfile::CpuOnly, ov,
            &cancelFlag, [&](const ReconProgress &pr) {
                if (writtenSlices == 2 && pr.completedSlabs >= 1) cancelFlag.store(true);
            });
        ASSERT_EQ(r.slicesWritten, writtenSlices);
        // Re-stamp recon_metadata.json with A's autoEstimateWindow=true jobSignature + legacy V1 seal (no autoWindowVerificationVersion)
        QJsonObject legacyObj = origAutoObj;
        legacyObj.insert(QStringLiteral("floatMin"), 0.0);
        legacyObj.insert(QStringLiteral("floatMax"), static_cast<double>(refAutoFMax * 0.5f));
        ct::helical::OfflineSlabLedger leg;
        leg.runGeneration = ct::helical::generateOfflineRunGeneration();
        leg.autoWindowVerificationVersion = 0; // legacy f5549a46 (V1 seal)
        for (int z = 0; z < writtenSlices; ++z) {
            ct::helical::CommittedSliceRecord rec;
            ASSERT_TRUE(ct::helical::computeSliceFileRecord(slicePath(dirPath, z), &rec));
            leg.committedSlices[z] = rec;
        }
        ct::helical::writeOfflineSlabLedgerToJson(&legacyObj, leg);
        ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(
            QDir(dirPath).filePath(QStringLiteral("recon_metadata.json")), legacyObj));
    };

    for (int legacyWritten : {2, 4}) {
        const QString legDir = tmp.filePath(QStringLiteral("out_legacy_poison_%1").arg(legacyWritten));
        buildLegacyPoisonedAutoDir(legDir, legacyWritten);
        const QString mp = QDir(legDir).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray metaBefore = readAll(mp);
        const QByteArray s0Before = readAll(slicePath(legDir, 0));

        ReconExportOptions expLeg = expAuto;
        expLeg.outputDir = legDir;
        const auto resLegRej = be.reconstructVolumeBatch(
            infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expLeg, HardwareProfile::CpuOnly, ov);
        EXPECT_FALSE(resLegRej.ok) << "legacyWritten=" << legacyWritten;
        EXPECT_TRUE(resLegRej.errorText.contains(QStringLiteral("Resume rejected")));
        EXPECT_EQ(readAll(mp), metaBefore);
        EXPECT_EQ(readAll(slicePath(legDir, 0)), s0Before);

        if (legacyWritten == 2) {
            // Attempting to forge autoWindowVerificationVersion onto a V1-sealed metadata MUST fail seal check!
            QJsonObject forged = QJsonDocument::fromJson(metaBefore).object();
            forged.insert(QStringLiteral("autoWindowVerificationVersion"), ct::helical::kVerifiedAutoWindowVersion);
            ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(mp, forged));
            const auto resForge = be.reconstructVolumeBatch(
                infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expLeg, HardwareProfile::CpuOnly, ov);
            EXPECT_FALSE(resForge.ok);
            EXPECT_TRUE(resForge.errorText.contains(QStringLiteral("Resume rejected")));
        }
    }

    // Normal legacy 2-slice auto-window directory (true A window, V1 seal) -> resumes cleanly & matches autoRef 4/4!
    {
        const QString normDir = tmp.filePath(QStringLiteral("out_legacy_normal_auto"));
        ASSERT_TRUE(QDir().mkpath(normDir));
        for (int z = 0; z < 2; ++z) {
            QFile f(slicePath(normDir, z));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(f.write(autoRef[static_cast<std::size_t>(z)]), autoRef[static_cast<std::size_t>(z)].size());
        }
        QJsonObject normObj = origAutoObj;
        ct::helical::OfflineSlabLedger leg;
        leg.runGeneration = ct::helical::generateOfflineRunGeneration();
        leg.autoWindowVerificationVersion = 0; // legacy V1 seal
        for (int z = 0; z < 2; ++z) {
            ct::helical::CommittedSliceRecord rec;
            ASSERT_TRUE(ct::helical::computeSliceFileRecord(slicePath(normDir, z), &rec));
            leg.committedSlices[z] = rec;
        }
        ct::helical::writeOfflineSlabLedgerToJson(&normObj, leg);
        ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(
            QDir(normDir).filePath(QStringLiteral("recon_metadata.json")), normObj));

        ReconExportOptions expNorm = expAuto;
        expNorm.outputDir = normDir;
        const auto resNorm = be.reconstructVolumeBatch(
            infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expNorm, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resNorm.ok) << resNorm.errorText.toStdString();
        EXPECT_EQ(resNorm.slicesSkipped, 2);
        EXPECT_EQ(resNorm.slicesWritten, 2);
        EXPECT_NEAR(resNorm.usedFloatMax, refAutoFMax, 1e-6f);
        for (int z = 0; z < 4; ++z) {
            EXPECT_EQ(readAll(slicePath(normDir, z)), autoRef[static_cast<std::size_t>(z)]) << "slice=" << z;
        }
    }

    // Legacy fixed-window directory (V1 seal, no autoWindowVerificationVersion) -> zero forced migration!
    {
        const QString fixDir = tmp.filePath(QStringLiteral("out_legacy_fixed"));
        ReconExportOptions expFix = expBase;
        expFix.outputDir = fixDir;
        expFix.skipExistingSlabs = true;
        ASSERT_TRUE(be.reconstructVolumeBatch(
                        infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expFix, HardwareProfile::CpuOnly, ov)
                        .ok);
        const QJsonObject fixMeta = QJsonDocument::fromJson(readAll(QDir(fixDir).filePath(QStringLiteral("recon_metadata.json")))).object();
        EXPECT_FALSE(fixMeta.contains(QStringLiteral("autoWindowVerificationVersion")));
        ASSERT_TRUE(QFile::remove(slicePath(fixDir, 3)));
        const auto resFix = be.reconstructVolumeBatch(
            infoARestored2, geom, smallRoi, cache.darkPixels, cache.airPixels, expFix, HardwareProfile::CpuOnly, ov);
        ASSERT_TRUE(resFix.ok) << resFix.errorText.toStdString();
        EXPECT_EQ(resFix.slicesSkipped, 2);
        EXPECT_EQ(resFix.slicesWritten, 2);
        for (int z = 0; z < 4; ++z) {
            EXPECT_EQ(readAll(slicePath(fixDir, z)), refA[static_cast<std::size_t>(z)]) << "slice=" << z;
        }
    }

    // 6) Narrow-window (~1e-4 span) regression: scaled projections (fpA * 0.0013f, true floatMax ~0.000107 vs wrong 0.0001)
    //    Both v0 (legacy f5549a46) and v1 (prior cafd3f4f loose-tolerance upgrade) dirs with 2 or 4 slices MUST REJECT
    //    without upgrading or altering files; normal narrow-window v0/v1 controls resume with 0 pixel diff!
    {
        std::vector<float> projNarrow = fpA.projections;
        for (float &v : projNarrow) v *= 0.0013f;
        const QString narrowProjDir = tmp.filePath(QStringLiteral("proj_narrow"));
        ASSERT_TRUE(writeSyntheticRvctDataset(narrowProjDir, ph.geom, projNarrow, 40000.0f));
        const ReconDatasetInfo infoNarrow = scanReconDataset(narrowProjDir);
        ASSERT_TRUE(infoNarrow.valid);

        const QString outNarrowRef = tmp.filePath(QStringLiteral("out_narrow_ref"));
        ReconExportOptions expNarrow = expAuto;
        expNarrow.outputDir = outNarrowRef;
        const auto resNarrowRef = be.reconstructVolumeBatch(
            infoNarrow, geom, smallRoi, cache.darkPixels, cache.airPixels, expNarrow, HardwareProfile::CpuOnly, ov);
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
                const QString d = tmp.filePath(QStringLiteral("out_narrow_poison_v%1_%2").arg(priorVer).arg(writtenSlices));
                ASSERT_TRUE(QDir().mkpath(d));
                ReconExportOptions expW = expBase;
                expW.outputDir = d;
                expW.autoEstimateWindow = false;
                expW.floatMin = 0.0f;
                expW.floatMax = 0.0001f; // ~6.9e-6 below narrowFMax (~6.5% error, previously slipped under 1e-5f!)
                expW.skipExistingSlabs = false;
                std::atomic<bool> cFlag{false};
                const auto rw = be.reconstructVolumeBatch(
                    infoNarrow, geom, smallRoi, cache.darkPixels, cache.airPixels, expW, HardwareProfile::CpuOnly, ov,
                    &cFlag, [&](const ReconProgress &pr) {
                        if (writtenSlices == 2 && pr.completedSlabs >= 1) cFlag.store(true);
                    });
                ASSERT_EQ(rw.slicesWritten, writtenSlices);

                QJsonObject legObj = origNarrowObj;
                legObj.insert(QStringLiteral("floatMin"), 0.0);
                legObj.insert(QStringLiteral("floatMax"), 0.0001);
                ct::helical::OfflineSlabLedger leg;
                leg.runGeneration = ct::helical::generateOfflineRunGeneration();
                leg.autoWindowVerificationVersion = priorVer;
                for (int z = 0; z < writtenSlices; ++z) {
                    ct::helical::CommittedSliceRecord rec;
                    ASSERT_TRUE(ct::helical::computeSliceFileRecord(slicePath(d, z), &rec));
                    leg.committedSlices[z] = rec;
                }
                ct::helical::writeOfflineSlabLedgerToJson(&legObj, leg);
                const QString mp = QDir(d).filePath(QStringLiteral("recon_metadata.json"));
                ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(mp, legObj));
                const QByteArray metaBefore = readAll(mp);
                const QByteArray s0Before = readAll(slicePath(d, 0));

                ReconExportOptions expTry = expNarrow;
                expTry.outputDir = d;
                const auto resRej = be.reconstructVolumeBatch(
                    infoNarrow, geom, smallRoi, cache.darkPixels, cache.airPixels, expTry, HardwareProfile::CpuOnly, ov);
                EXPECT_FALSE(resRej.ok) << "priorVer=" << priorVer << " written=" << writtenSlices;
                EXPECT_TRUE(resRej.errorText.contains(QStringLiteral("Resume rejected")));
                EXPECT_EQ(readAll(mp), metaBefore);
                EXPECT_EQ(readAll(slicePath(d, 0)), s0Before);
            }

            // Normal narrow-window control (true narrowFMax, 2 slices written under v0 or v1) -> resumes with 0 diff!
            const QString ctrlD = tmp.filePath(QStringLiteral("out_narrow_ctrl_v%1").arg(priorVer));
            ASSERT_TRUE(QDir().mkpath(ctrlD));
            for (int z = 0; z < 2; ++z) {
                QFile f(slicePath(ctrlD, z));
                ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
                ASSERT_EQ(f.write(narrowRef[static_cast<std::size_t>(z)]), narrowRef[static_cast<std::size_t>(z)].size());
            }
            QJsonObject ctrlObj = origNarrowObj;
            ct::helical::OfflineSlabLedger ctrlLeg;
            ctrlLeg.runGeneration = ct::helical::generateOfflineRunGeneration();
            ctrlLeg.autoWindowVerificationVersion = priorVer;
            for (int z = 0; z < 2; ++z) {
                ct::helical::CommittedSliceRecord rec;
                ASSERT_TRUE(ct::helical::computeSliceFileRecord(slicePath(ctrlD, z), &rec));
                ctrlLeg.committedSlices[z] = rec;
            }
            ct::helical::writeOfflineSlabLedgerToJson(&ctrlObj, ctrlLeg);
            ASSERT_TRUE(ct::helical::writeMetadataJsonAtomic(
                QDir(ctrlD).filePath(QStringLiteral("recon_metadata.json")), ctrlObj));
            ReconExportOptions expCtrlN = expNarrow;
            expCtrlN.outputDir = ctrlD;
            const auto resCtrlN = be.reconstructVolumeBatch(
                infoNarrow, geom, smallRoi, cache.darkPixels, cache.airPixels, expCtrlN, HardwareProfile::CpuOnly, ov);
            ASSERT_TRUE(resCtrlN.ok) << "priorVer=" << priorVer << ": " << resCtrlN.errorText.toStdString();
            EXPECT_EQ(resCtrlN.slicesSkipped, 2);
            EXPECT_EQ(resCtrlN.slicesWritten, 2);
            for (int z = 0; z < 4; ++z) {
                EXPECT_EQ(readAll(slicePath(ctrlD, z)), narrowRef[static_cast<std::size_t>(z)]) << "slice=" << z;
            }
        }
    }
}

TEST(CtReconTest, BatchQueueDiscoveryFourAngleRoiExpansionAndEndToEndWithFailureIsolation) {
    // 1) 4-angle overlapped ROI auto-extraction (+5% X/Y and +5% Z expansion, no clipping)
    OrthogonalScoutResult sc;
    sc.ok = true;
    sc.width = 200;
    sc.height = 160;
    sc.uMinMm = -50.0;
    sc.uMaxMm = 50.0;
    sc.zMinMm = -40.0;
    sc.zMaxMm = 40.0;
    sc.validZMinMm = -30.0;
    sc.validZMaxMm = 30.0;
    sc.baseCorPx = 100.0;
    sc.isoMmPerDetPx = 0.5;
    sc.front0Deg.assign(static_cast<std::size_t>(sc.width) * sc.height, 0.0f);
    sc.back180Deg.assign(static_cast<std::size_t>(sc.width) * sc.height, 0.0f);
    sc.side90Deg.assign(static_cast<std::size_t>(sc.width) * sc.height, 0.0f);
    sc.side270Deg.assign(static_cast<std::size_t>(sc.width) * sc.height, 0.0f);

    // Paint an asymmetric workpiece silhouette: Y in [-12, +18] across 0°+180°, X in [-15, +10] across 90°+270°, Z in [-16, +14]
    auto paintBox = [&](std::vector<float> &img, double u0, double u1, double z0, double z1, float val) {
        const double mmU = (sc.uMaxMm - sc.uMinMm) / sc.width;
        const double mmZ = (sc.zMaxMm - sc.zMinMm) / sc.height;
        for (int iy = 0; iy < sc.height; ++iy) {
            const double z = sc.zMaxMm - (iy + 0.5) * mmZ;
            if (z < z0 || z > z1) continue;
            for (int ix = 0; ix < sc.width; ++ix) {
                const double u = sc.uMinMm + (ix + 0.5) * mmU;
                if (u >= u0 && u <= u1) {
                    img[static_cast<std::size_t>(iy) * sc.width + ix] = val;
                }
            }
        }
    };
    paintBox(sc.front0Deg, -12.0, 12.0, -16.0, 14.0, 1.2f);
    paintBox(sc.back180Deg, -8.0, 18.0, -16.0, 14.0, 1.2f);  // Opposite view reveals +18mm flange!
    paintBox(sc.side90Deg, -15.0, 8.0, -16.0, 14.0, 1.1f);
    paintBox(sc.side270Deg, -10.0, 10.0, -16.0, 14.0, 1.1f);

    ReconRoiBox fallback = {-30.0, 30.0, -30.0, 30.0, -25.0, 25.0};
    double bestCorZ = 0.0;
    const ReconRoiBox expanded = computeExpandedFourAngleRoi(sc, fallback, 100.0, 0.05, 0.05, &bestCorZ);
    // Must cover full 4-angle outer silhouette PLUS +5% margin in X, Y, and Z!
    EXPECT_LT(expanded.yMinMm, -12.5);
    EXPECT_GT(expanded.yMaxMm, 18.5);
    EXPECT_LT(expanded.xMinMm, -15.5);
    EXPECT_GT(expanded.xMaxMm, 10.5);
    EXPECT_LT(expanded.zMinMm, -16.5);
    EXPECT_GT(expanded.zMaxMm, 14.5);
    EXPECT_GE(bestCorZ, -16.0);
    EXPECT_LE(bestCorZ, 14.0);

    // 2) Parent directory scan discovery + collision-free output path resolution + unattended batch run
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString parentDir = tmp.filePath(QStringLiteral("scans"));
    const QString scanADir = QDir(parentDir).filePath(QStringLiteral("part_A"));
    const QString scanBDir = QDir(parentDir).filePath(QStringLiteral("part_B"));
    const QString badDir = QDir(parentDir).filePath(QStringLiteral("part_corrupt"));
    const QString outRoot = tmp.filePath(QStringLiteral("batch_out"));
    ASSERT_TRUE(QDir().mkpath(badDir));

    // Use 80-col detector (40 mm isocenter FOV > 28 mm cylinder diameter) so phantom is untruncated for COR
    const auto phA = makeCylinderAndOffCenterSpherePhantom(60, 360.0, 32, 80, 2.5);
    const auto phB = makeCylinderAndOffCenterSpherePhantom(60, 360.0, 32, 80, -2.0);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fpA = be.forwardProjectVolume(phA.geom, phA.roi, phA.volZyx, HardwareProfile::CpuOnly);
    const auto fpB = be.forwardProjectVolume(phB.geom, phB.roi, phB.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpA.ok && fpB.ok);

    ASSERT_TRUE(writeSyntheticRvctDataset(QDir(scanADir).filePath(QStringLiteral("Projection Data")),
                                          phA.geom, fpA.projections, 40000.0f));
    ASSERT_TRUE(writeSyntheticRvctDataset(scanBDir, phB.geom, fpB.projections, 40000.0f));

    const QStringList discovered = discoverScanDirectories(parentDir, 3);
    ASSERT_EQ(discovered.size(), 2);
    EXPECT_TRUE(discovered[0].endsWith(QStringLiteral("part_A")));
    EXPECT_TRUE(discovered[1].endsWith(QStringLiteral("part_B")));

    QStringList usedOut;
    const QString o1 = resolveBatchItemOutputDir(scanADir, BatchQueueOutputMode::UnifiedRoot, outRoot, &usedOut);
    const QString o2 = resolveBatchItemOutputDir(scanADir, BatchQueueOutputMode::UnifiedRoot, outRoot, &usedOut);
    EXPECT_NE(o1.toLower(), o2.toLower());
    EXPECT_TRUE(o2.endsWith(QStringLiteral("part_A_2")));

    std::vector<BatchQueueItem> queue;
    BatchQueueItem itA; itA.inputDir = scanADir; itA.displayName = QStringLiteral("part_A");
    BatchQueueItem itBad; itBad.inputDir = badDir; itBad.displayName = QStringLiteral("part_corrupt");
    BatchQueueItem itB; itB.inputDir = scanBDir; itB.displayName = QStringLiteral("part_B");
    queue.push_back(itA);
    queue.push_back(itBad);
    queue.push_back(itB);

    BatchQueueOptions bOpts;
    bOpts.outputMode = BatchQueueOutputMode::UnifiedRoot;
    bOpts.unifiedOutputRoot = outRoot;
    bOpts.expandXYFrac = 0.05;
    bOpts.expandZFrac = 0.05;
    bOpts.useHighestAccuracyCor = true;
    bOpts.fallbackToHeaderCorOnFailure = false;
    bOpts.corTemplate.coarseHalfRangePx = 6.0;
    bOpts.corTemplate.coarseStepPx = 2.0;
    bOpts.corTemplate.fineHalfRangePx = 1.5;
    bOpts.corTemplate.fineStepPx = 0.25;
    bOpts.darkFlatTemplate.airMode = AirFieldMode::FixedScalar;
    bOpts.darkFlatTemplate.airFixedValue = 40000.0;
    bOpts.darkFlatTemplate.perViewAirDriftNorm = false;
    bOpts.exportTemplate.bitDepth = OutputBitDepth::UInt16;
    bOpts.exportTemplate.autoEstimateWindow = true;
    bOpts.exportTemplate.skipExistingSlabs = true;
    bOpts.hardwareProfile = HardwareProfile::CpuOnly;
    bOpts.preferredBackend = ReconBackendKind::LeapCpu;

    int previewCount = 0;
    const BatchQueueSummary sum = runReconBatchQueue(
        queue, bOpts, nullptr, nullptr, nullptr,
        [&](int, const ReconSliceResult &sl, const OrthogonalScoutResult &, const ReconRoiBox &, double) {
            if (sl.ok) ++previewCount;
        });

    EXPECT_EQ(sum.completedItems, 2);
    EXPECT_EQ(sum.failedItems, 1);
    EXPECT_FALSE(sum.canceled);
    EXPECT_EQ(previewCount, 2);
    EXPECT_EQ(sum.items[0].state, BatchQueueItemState::Completed);
    EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Failed);
    EXPECT_EQ(sum.items[2].state, BatchQueueItemState::Completed);
    EXPECT_NEAR(sum.items[0].calibratedCorPx, phA.geom.uCorPx, 0.5);
    EXPECT_NEAR(sum.items[2].calibratedCorPx, phB.geom.uCorPx, 0.5);
    EXPECT_TRUE(QFileInfo::exists(sum.summaryJsonPath));
    EXPECT_GT(sum.items[0].slicesWritten, 0);
    EXPECT_GT(sum.items[2].slicesWritten, 0);
    EXPECT_FALSE(lastBatchQueueDiagnosticSnapshot().isEmpty());
}

TEST(CtReconTest, MultiZAntiClipping16BitWindowAndBatchAuditRegressions) {
    // 1) Multi-Z anti-clipping 16-bit auto-window:
    // Center slice (z ~ 0) has low-density cylinder (mu=0.02); upper slices (z in [4.5, 7.0])
    // contain a dense metal insert (mu=0.22) occupying <1% of slice area.
    // The old single-center-slice p995*1.15 window (~0.025) would saturate the dense metal to 65535;
    // the new multi-Z probe + peak anti-clipping formula must cover mu=0.22 with 0 clipped pixels!
    auto ph = makeCylinderAndOffCenterSpherePhantom(/*numAngles=*/48, 360.0, /*detRows=*/40, /*detCols=*/80);
    ph.roi = {-16.0, 16.0, -16.0, 16.0, -8.0, 8.0};
    ph.nx = ph.roi.nx(ph.geom.voxelWidthMm);
    ph.ny = ph.roi.ny(ph.geom.voxelWidthMm);
    ph.nz = ph.roi.nz(ph.geom.voxelHeightMm);
    ph.volZyx.assign(static_cast<std::size_t>(ph.nz) * ph.ny * ph.nx, 0.0f);
    for (int iz = 0; iz < ph.nz; ++iz) {
        const double z = ph.roi.zMinMm + (static_cast<double>(iz) + 0.5) * ph.geom.voxelHeightMm;
        for (int iy = 0; iy < ph.ny; ++iy) {
            const double y = ph.roi.yMinMm + (static_cast<double>(iy) + 0.5) * ph.geom.voxelWidthMm;
            for (int ix = 0; ix < ph.nx; ++ix) {
                const double x = ph.roi.xMinMm + (static_cast<double>(ix) + 0.5) * ph.geom.voxelWidthMm;
                float val = (std::hypot(x, y) <= 10.0 && std::abs(z) <= 7.0) ? 0.02f : 0.0f;
                // High-density metal pin ONLY near upper Z (around 85-90% of Z range!)
                if (z >= 4.5 && z <= 7.0 && std::hypot(x - 3.0, y + 2.0) <= 2.5) {
                    val = 0.22f;
                }
                ph.volZyx[(static_cast<std::size_t>(iz) * ph.ny + iy) * ph.nx + ix] = val;
            }
        }
    }

    LeapReconBackend cpuBe(/*forceCpu=*/true);
    const auto fp = cpuBe.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString scanDir = tmp.filePath(QStringLiteral("dense_top_scan"));
    const QString outDir = tmp.filePath(QStringLiteral("dense_top_u16"));
    ASSERT_TRUE(writeSyntheticRvctDataset(scanDir, ph.geom, fp.projections, 40000.0f));

    const auto info = scanReconDataset(scanDir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    auto geom = info.detectedGeometry;
    geom.darkFlat.airMode = AirFieldMode::FixedScalar;
    geom.darkFlat.airFixedValue = 40000.0;
    geom.darkFlat.perViewAirDriftNorm = false;

    DarkFlatCache df;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &df, &err)) << err.toStdString();

    ReconExportOptions expOpts;
    expOpts.outputDir = outDir;
    expOpts.bitDepth = OutputBitDepth::UInt16;
    expOpts.autoEstimateWindow = true;
    expOpts.backend = ReconBackendKind::LeapCpu;

    const auto batchRes = cpuBe.reconstructVolumeBatch(
        info, geom, ph.roi, df.darkPixels, df.airPixels, expOpts, HardwareProfile::CpuOnly);
    ASSERT_TRUE(batchRes.ok) << batchRes.errorText.toStdString();
    EXPECT_GT(batchRes.usedFloatMax, 0.20f)
        << "Multi-Z probe must capture dense upper-Z metal peak instead of center-slice p995";

    // Inspect exported 16-bit TIFF at upper metal slice (iz = 28, z = +6.25 mm): must NOT clip to 65535!
    const QString upperPath = QDir(outDir).filePath(QStringLiteral("slice_00028.tiff"));
    ASSERT_TRUE(ct::helical::validateExistingSliceTiff(upperPath, ph.nx, ph.ny, OutputBitDepth::UInt16));
    QFile tf(upperPath);
    ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
    const QByteArray bytes = tf.readAll();
    const std::size_t pixBytes = static_cast<std::size_t>(ph.nx) * static_cast<std::size_t>(ph.ny) * sizeof(std::uint16_t);
    ASSERT_GE(static_cast<std::size_t>(bytes.size()), 8 + pixBytes);
    const auto *u16 = reinterpret_cast<const std::uint16_t *>(bytes.constData() + 8);
    int satCount = 0;
    std::uint16_t maxU16 = 0;
    for (int i = 0; i < ph.nx * ph.ny; ++i) {
        if (u16[i] == 65535) ++satCount;
        maxU16 = std::max(maxU16, u16[i]);
    }
    EXPECT_EQ(satCount, 0) << "Dense upper-Z slice must not saturate to 65535 under multi-Z auto-window";
    EXPECT_GT(maxU16, 20000) << "Dynamic range should remain well-utilized";

    // 2) Token-boundary discovery: `aircraft_0000.tif`..`aircraft_0009.tif` must NOT be filtered as air frames!
    const QString airParent = tmp.filePath(QStringLiteral("token_test_root"));
    const QString aircraftDir = QDir(airParent).filePath(QStringLiteral("aircraft_scan"));
    ASSERT_TRUE(QDir().mkpath(aircraftDir));
    for (int i = 0; i < 10; ++i) {
        QFile f(QDir(aircraftDir).filePath(QStringLiteral("aircraft_%1.tif").arg(i, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        f.write("II\x2a\x00", 4);
    }
    const QStringList foundAircraft = discoverScanDirectories(airParent, 3);
    ASSERT_EQ(foundAircraft.size(), 1);
    EXPECT_TRUE(foundAircraft[0].endsWith(QStringLiteral("aircraft_scan")));

    // 3) Two-pass output collision guard (new empty item 0 vs pre-assigned item 1 with same leaf name)
    const QString outCollisionRoot = tmp.filePath(QStringLiteral("collision_out"));
    std::vector<BatchQueueItem> colQueue;
    BatchQueueItem newItem;
    newItem.inputDir = tmp.filePath(QStringLiteral("lot2/part_A"));
    newItem.displayName = QStringLiteral("part_A");
    newItem.enabled = false; // Skip actual recon; verify two-pass outputDir reservation!
    BatchQueueItem oldItem;
    oldItem.inputDir = tmp.filePath(QStringLiteral("lot1/part_A"));
    oldItem.displayName = QStringLiteral("part_A");
    oldItem.outputDir = QDir(outCollisionRoot).filePath(QStringLiteral("part_A"));
    oldItem.enabled = false;
    colQueue.push_back(newItem);
    colQueue.push_back(oldItem);

    BatchQueueOptions colOpts;
    colOpts.outputMode = BatchQueueOutputMode::UnifiedRoot;
    colOpts.unifiedOutputRoot = outCollisionRoot;
    const BatchQueueSummary colSum = runReconBatchQueue(colQueue, colOpts);
    ASSERT_EQ(colSum.items.size(), 2u);
    EXPECT_NE(colSum.items[0].outputDir.toLower(), colSum.items[1].outputDir.toLower());
    EXPECT_TRUE(colSum.items[0].outputDir.endsWith(QStringLiteral("part_A_2")));

    // 4) SiblingDirectory mode must ignore stale unifiedOutputRoot when writing batch_recon_summary.json
    const QString staleRoot = tmp.filePath(QStringLiteral("stale_unified_root"));
    BatchQueueOptions sibOpts;
    sibOpts.outputMode = BatchQueueOutputMode::SiblingDirectory;
    sibOpts.unifiedOutputRoot = staleRoot;
    BatchQueueItem sibItem;
    sibItem.inputDir = scanDir;
    sibItem.enabled = false;
    const BatchQueueSummary sibSum = runReconBatchQueue({sibItem}, sibOpts);
    EXPECT_FALSE(sibSum.summaryJsonPath.startsWith(QDir::cleanPath(staleRoot), Qt::CaseInsensitive));
    EXPECT_TRUE(QFileInfo::exists(sibSum.summaryJsonPath));
}

TEST(CtReconTest, RawBinaryMultiTypeEndianHeaderAndPerItemBatchManualAutoModes) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());

    // 1) Unit-test all 6 RawProjectionPixelType decoders x (Little-Endian, Big-Endian) + 512 B header + size check
    const int r = 4, c = 5;
    const int hdrBytes = 512;
    const std::vector<double> expectedVals = {
        0, 1, 2, 15, 31, 42, 63, 77, 88, 100,
        120, 140, 155, 175, 190, 205, 220, 235, 244, 250};

    auto writeRawFile = [&](const QString &path, RawProjectionPixelType type, bool bigEndian,
                            const std::vector<double> &vals, int headerSize) {
        QFile f(path);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray hdr(headerSize, '\x5A');
        ASSERT_EQ(f.write(hdr), headerSize);
        for (double dv : vals) {
            if (type == RawProjectionPixelType::UInt8) {
                const quint8 v = static_cast<quint8>(dv);
                f.write(reinterpret_cast<const char *>(&v), 1);
            } else if (type == RawProjectionPixelType::UInt16) {
                quint16 v = static_cast<quint16>(dv);
                v = bigEndian ? qToBigEndian<quint16>(v) : qToLittleEndian<quint16>(v);
                f.write(reinterpret_cast<const char *>(&v), 2);
            } else if (type == RawProjectionPixelType::Int16) {
                qint16 v = static_cast<qint16>(dv - 120.0);
                v = bigEndian ? qToBigEndian<qint16>(v) : qToLittleEndian<qint16>(v);
                f.write(reinterpret_cast<const char *>(&v), 2);
            } else if (type == RawProjectionPixelType::UInt32) {
                quint32 v = static_cast<quint32>(dv * 1000.0);
                v = bigEndian ? qToBigEndian<quint32>(v) : qToLittleEndian<quint32>(v);
                f.write(reinterpret_cast<const char *>(&v), 4);
            } else if (type == RawProjectionPixelType::Int32) {
                qint32 v = static_cast<qint32>((dv - 120.0) * 1000.0);
                v = bigEndian ? qToBigEndian<qint32>(v) : qToLittleEndian<qint32>(v);
                f.write(reinterpret_cast<const char *>(&v), 4);
            } else {
                float fv = static_cast<float>(dv * 0.25);
                quint32 u = 0;
                std::memcpy(&u, &fv, 4);
                u = bigEndian ? qToBigEndian<quint32>(u) : qToLittleEndian<quint32>(u);
                f.write(reinterpret_cast<const char *>(&u), 4);
            }
        }
    };

    const RawProjectionPixelType allTypes[] = {
        RawProjectionPixelType::UInt8, RawProjectionPixelType::UInt16, RawProjectionPixelType::Int16,
        RawProjectionPixelType::UInt32, RawProjectionPixelType::Int32, RawProjectionPixelType::Float32};
    for (RawProjectionPixelType pt : allTypes) {
        for (bool be : {false, true}) {
            const QString fp = tmp.filePath(QStringLiteral("t_%1_%2.bin").arg(static_cast<int>(pt)).arg(be ? 1 : 0));
            writeRawFile(fp, pt, be, expectedVals, hdrBytes);
            QString msg;
            ASSERT_TRUE(ct::helical::validateRawFrameFileSize(fp, r, c, hdrBytes, pt, nullptr, nullptr, &msg))
                << msg.toStdString();
            std::vector<float> decoded;
            QString err;
            ASSERT_TRUE(ct::helical::readRawProjectionFrameFloat32(fp, r, c, hdrBytes, pt, be, &decoded, &err))
                << err.toStdString();
            ASSERT_EQ(decoded.size(), expectedVals.size());
            for (std::size_t i = 0; i < expectedVals.size(); ++i) {
                double ref = expectedVals[i];
                if (pt == RawProjectionPixelType::Int16) ref -= 120.0;
                else if (pt == RawProjectionPixelType::UInt32) ref *= 1000.0;
                else if (pt == RawProjectionPixelType::Int32) ref = (ref - 120.0) * 1000.0;
                else if (pt == RawProjectionPixelType::Float32) ref *= 0.25;
                EXPECT_NEAR(decoded[i], static_cast<float>(ref), 1e-4f);
            }
        }
    }
    // Truncated RAW size detection must reject Float32 on a UInt16 file
    const QString u16File = tmp.filePath(QStringLiteral("t_1_0.bin"));
    QString truncMsg;
    EXPECT_FALSE(ct::helical::validateRawFrameFileSize(
        u16File, r, c, hdrBytes, RawProjectionPixelType::Float32, nullptr, nullptr, &truncMsg));
    EXPECT_TRUE(truncMsg.contains(QStringLiteral("mismatch")));

    // 2) Full CBCT end-to-end batch queue on headerless Big-Endian UInt16 custom-extension RAW (.myproj)
    //    using per-item manual geometry + locked manual COR + locked manual ROI!
    const PhantomSpec spec = makeCylinderAndOffCenterSpherePhantom(48, 360.0, 36, 64);
    const ReconGeometry &geom = spec.geom;
    const ReconRoiBox &roi = spec.roi;
    auto be = createReconBackend(ReconModality::ConeBeam, ReconBackendKind::LeapCpu);
    const auto fpRes = be->forwardProjectVolume(geom, roi, spec.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpRes.ok) << fpRes.errorText.toStdString();

    const QString rawScanDir = tmp.filePath(QStringLiteral("custom_raw_scan"));
    ASSERT_TRUE(QDir().mkpath(rawScanDir));
    const std::size_t framePx = static_cast<std::size_t>(geom.detRows) * geom.detCols;
    const float i0 = 40000.0f;
    for (int v = 0; v < geom.totalFrames; ++v) {
        const QString fpath = QDir(rawScanDir).filePath(QStringLiteral("proj_%1.myproj").arg(v, 4, 10, QLatin1Char('0')));
        QFile f(fpath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        QByteArray hdr(hdrBytes, '\0');
        ASSERT_EQ(f.write(hdr), hdrBytes);
        const float *att = fpRes.projections.data() + static_cast<std::size_t>(v) * framePx;
        std::vector<quint16> beBuf(framePx);
        for (int row = 0; row < geom.detRows; ++row) {
            const int srcRow = geom.verticalFlip ? (geom.detRows - 1 - row) : row;
            for (int col = 0; col < geom.detCols; ++col) {
                const float p = att[static_cast<std::size_t>(srcRow) * geom.detCols + col];
                const quint16 val = static_cast<quint16>(std::clamp(std::lround(i0 * std::exp(-p)), 1L, 65535L));
                beBuf[static_cast<std::size_t>(row) * geom.detCols + col] = qToBigEndian<quint16>(val);
            }
        }
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(beBuf.data()), static_cast<qint64>(framePx * 2)),
                  static_cast<qint64>(framePx * 2));
    }

    // Standard scan without forceRawBinary must not match unknown .myproj extension; forceRawBinary must succeed!
    EXPECT_FALSE(scanReconDataset(rawScanDir, false).valid);
    const auto forcedInfo = scanReconDataset(rawScanDir, true);
    ASSERT_TRUE(forcedInfo.valid) << forcedInfo.errorText.toStdString();
    EXPECT_FALSE(forcedInfo.hasMetadataFile);
    EXPECT_EQ(forcedInfo.format, ProjectionFormat::RawBinary);
    EXPECT_EQ(forcedInfo.framePaths.size(), geom.totalFrames);

    // Cache key & resume job signature must change when rawPixelType changes
    ReconGeometry gU16 = geom;
    gU16.rawHeaderBytes = hdrBytes;
    gU16.rawPixelType = RawProjectionPixelType::UInt16;
    gU16.rawBigEndian = true;
    gU16.forceRawBinary = true;
    gU16.darkFlat.airMode = AirFieldMode::FixedScalar;
    gU16.darkFlat.airFixedValue = i0;
    gU16.darkFlat.perViewAirDriftNorm = false;

    ReconGeometry gF32 = gU16;
    gF32.rawPixelType = RawProjectionPixelType::Float32;
    EXPECT_NE(makeDarkFlatCacheKey(forcedInfo, gU16), makeDarkFlatCacheKey(forcedInfo, gF32));
    const std::vector<float> airVec(framePx, i0);
    ReconExportOptions expTmp;
    EXPECT_NE(computeUnifiedReconJobSignature(forcedInfo, gU16, roi, {}, airVec, expTmp, QStringLiteral("LEAP-CPU")),
              computeUnifiedReconJobSignature(forcedInfo, gF32, roi, {}, airVec, expTmp, QStringLiteral("LEAP-CPU")));

    // Execute batch queue item with manual geometry + locked manual COR + locked manual ROI
    BatchQueueItem item;
    item.inputDir = rawScanDir;
    item.displayName = QStringLiteral("custom_raw_scan");
    item.useCustomGeometry = true;
    item.customGeometry = gU16;
    item.autoCor = false;
    item.manualCorPx = gU16.uCorPx;
    item.autoRoi = false;
    item.manualRoi = roi;

    BatchQueueOptions bOpts;
    bOpts.outputMode = BatchQueueOutputMode::UnifiedRoot;
    bOpts.unifiedOutputRoot = tmp.filePath(QStringLiteral("raw_batch_out"));
    bOpts.hardwareProfile = HardwareProfile::CpuOnly;
    bOpts.preferredBackend = ReconBackendKind::LeapCpu;
    bOpts.exportTemplate.bitDepth = OutputBitDepth::UInt16;
    bOpts.exportTemplate.autoEstimateWindow = true;

    const BatchQueueSummary sum = runReconBatchQueue({item}, bOpts);
    ASSERT_EQ(sum.completedItems, 1) << (sum.items.empty() ? "" : sum.items[0].errorText.toStdString());
    EXPECT_EQ(sum.failedItems, 0);
    EXPECT_NEAR(sum.items[0].calibratedCorPx, gU16.uCorPx, 1e-4);
    EXPECT_NEAR(sum.items[0].usedRoi.zMinMm, roi.zMinMm, 1e-4);
    EXPECT_NEAR(sum.items[0].usedRoi.zMaxMm, roi.zMaxMm, 1e-4);
    EXPECT_GT(sum.items[0].slicesWritten, 0);
}

TEST(CtReconTest, AutoZRoiBottomExpansionProtectsPlatformInterface) {
    // Construct a 4-angle scout where the part rests right at validZMinMm (-100 mm)
    // inside physical scan range [-130, +130] mm.
    OrthogonalScoutResult sc;
    sc.ok = true;
    sc.width = 128;
    sc.height = 260;
    sc.uMinMm = -40.0;
    sc.uMaxMm = +40.0;
    sc.zMinMm = -130.0;
    sc.zMaxMm = +130.0;
    sc.validZMinMm = -100.0;
    sc.validZMaxMm = +100.0;
    sc.mmPerPxU = 80.0 / 128.0;
    sc.mmPerPxZ = 260.0 / 260.0;
    sc.baseCorPx = 500.0;
    sc.isoMmPerDetPx = 0.05;
    sc.front0Deg.assign(static_cast<std::size_t>(sc.width) * sc.height, 0.0f);
    sc.back180Deg = sc.front0Deg;
    sc.side90Deg = sc.front0Deg;
    sc.side270Deg = sc.front0Deg;

    // Place a slender cylinder (radius ~12 mm) spanning Z = [-100 mm, +60 mm]
    // Canvas row 0 is +130 mm -> Z = +60 mm is row 70; Z = -100 mm is row 230.
    for (int y = 70; y <= 230; ++y) {
        for (int x = 46; x <= 82; ++x) {
            const std::size_t off = static_cast<std::size_t>(y) * sc.width + x;
            sc.front0Deg[off] = 1.2f;
            sc.back180Deg[off] = 1.2f;
            sc.side90Deg[off] = 1.2f;
            sc.side270Deg[off] = 1.2f;
        }
    }

    ReconRoiBox fallback{-35.0, 35.0, -35.0, 35.0, -100.0, 100.0};
    ReconGeometry helHint;
    helHint.modality = ReconModality::Helical;
    helHint.sodMm = 240.0;
    helHint.pitchMmPerTurn = 85.0;

    const ReconRoiBox roiDefault = computeExpandedFourAngleRoi(sc, fallback, 500.0, 0.05, 0.10, nullptr, &helHint);
    // Must expand cleanly BELOW the object bottom (-100 mm) and conservative validZMinMm to cover the platform seam!
    EXPECT_LT(roiDefault.zMinMm, -108.0);
    EXPECT_GE(roiDefault.zMinMm, sc.zMinMm);
    EXPECT_GT(roiDefault.zMaxMm, 72.0);
    // Bottom cushion must be at least as deep as top expansion relative to detected bounds [-100, +60]
    const double bottomMargin = -100.0 - roiDefault.zMinMm;
    const double topMargin = roiDefault.zMaxMm - 60.0;
    EXPECT_GE(bottomMargin, topMargin * 0.9);
}

TEST(CtReconTest, FanBeamFlatCurvedAndSingleSinogram2DClosedLoop) {
    LeapReconBackend be(/*forceCpu=*/true);

    // 1) Flat-detector & Curved-detector 2D Fan-Beam forward-project -> FBP closed loop
    for (FanDetectorType detType : {FanDetectorType::Flat, FanDetectorType::Curved}) {
        ReconGeometry g;
        g.modality = ReconModality::FanBeam;
        g.fanDetectorType = detType;
        g.sodMm = 200.0;
        g.sddMm = 400.0;
        g.pixelWidthMm = 1.0;
        g.pixelHeightMm = 1.0;
        g.voxelWidthMm = 0.5;
        g.voxelHeightMm = 0.5;
        g.detRows = 1;
        g.detCols = 96;
        g.totalFrames = 90;
        g.uCorPx = 47.5;
        g.vCenterPx = 0.0;
        g.startAngleDeg = 0.0;
        g.angularSpanDeg = 360.0;

        const ReconRoiBox roi = {-20.0, 20.0, -20.0, 20.0, -0.25, 0.25};
        const int nx = roi.nx(g.voxelWidthMm);
        const int ny = roi.ny(g.voxelWidthMm);
        std::vector<float> ph(static_cast<std::size_t>(nx) * ny, 0.0f);
        for (int iy = 0; iy < ny; ++iy) {
            const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * g.voxelWidthMm;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * g.voxelWidthMm;
                if (std::hypot(x, y) <= 13.0) ph[static_cast<std::size_t>(iy) * nx + ix] = 0.02f;
                if (std::hypot(x - 4.5, y + 3.0) <= 3.5) ph[static_cast<std::size_t>(iy) * nx + ix] = 0.06f;
            }
        }

        const auto fp = be.forwardProjectVolume(g, roi, ph, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
        std::vector<float> rec;
        QString err;
        ASSERT_TRUE(be.reconstructVolumeFromProjections(g, roi, fp.projections, HardwareProfile::CpuOnly,
                                                        &rec, nullptr, &err))
            << err.toStdString();
        const double bgMean = sliceRegionMean(rec, nx, ny, 0, roi, g.voxelWidthMm, -5.0, 4.0, 0.0, 3.0);
        const double insMean = sliceRegionMean(rec, nx, ny, 0, roi, g.voxelWidthMm, 4.5, -3.0, 0.0, 2.0);
        const double airMean = sliceRegionMean(rec, nx, ny, 0, roi, g.voxelWidthMm, 0.0, 0.0, 16.0, 19.0);
        EXPECT_NEAR(bgMean, 0.02, 0.004);
        EXPECT_NEAR(insMean, 0.06, 0.012);
        EXPECT_NEAR(airMean, 0.0, 0.004);

        // 2) Single 2D Sinogram TIFF end-to-end (scan -> auto FanBeam/SingleSinogram2D -> single slice + batch)
        if (detType == FanDetectorType::Flat) {
            QTemporaryDir tmp;
            ASSERT_TRUE(tmp.isValid());
            const QString sinoPath = tmp.filePath(QStringLiteral("fan_sinogram.tiff"));
            ASSERT_TRUE(ct::helical::saveSliceTiffFloat32(
                sinoPath, fp.projections.data(), g.detCols, g.totalFrames, 1.0));
            const auto sInfo = scanReconDataset(sinoPath);
            ASSERT_TRUE(sInfo.valid) << sInfo.errorText.toStdString();
            EXPECT_EQ(sInfo.inferredModality, ReconModality::FanBeam);
            EXPECT_EQ(sInfo.detectedGeometry.fanInputLayout, FanInputLayout::SingleSinogram2D);
            EXPECT_EQ(sInfo.detectedGeometry.totalFrames, g.totalFrames);
            EXPECT_EQ(sInfo.detectedGeometry.detCols, g.detCols);

            ReconGeometry sg = g;
            sg.fanInputLayout = FanInputLayout::SingleSinogram2D;
            DarkFlatCache dfCache;
            ASSERT_TRUE(ensureDarkFlatFields(sInfo, sg, &dfCache, &err)) << err.toStdString();
            const auto sl = be.reconstructSingleSlice(
                sInfo, sg, roi, dfCache.darkPixels, dfCache.airPixels, 0.0, HardwareProfile::CpuOnly);
            ASSERT_TRUE(sl.ok) << sl.errorText.toStdString();
            const double insSino = sliceRegionMean(sl.pixels, sl.width, sl.height, 0, roi, sg.voxelWidthMm, 4.5, -3.0, 0.0, 2.0);
            EXPECT_NEAR(insSino, 0.06, 0.012);
        }
    }
}

TEST(CtReconTest, LaminographyRotaryPlanarPosesCsvFbpAndOsSartTv) {
    LeapReconBackend be(/*forceCpu=*/true);

    // 1) RotaryTilted & PlanarCircular CL pose synthesis + 12-col poses.csv round-trip
    ReconGeometry clG;
    clG.modality = ReconModality::Laminography;
    clG.clTrajectoryMode = ClTrajectoryMode::RotaryTilted;
    clG.clTiltAngleDeg = 45.0;
    clG.sodMm = 180.0;
    clG.sddMm = 360.0;
    clG.pixelWidthMm = 1.0;
    clG.pixelHeightMm = 1.0;
    clG.voxelWidthMm = 1.0;
    clG.voxelHeightMm = 1.0;
    clG.detRows = 64;
    clG.detCols = 64;
    clG.totalFrames = 36;
    clG.uCorPx = 31.5;
    clG.vCenterPx = 31.5;
    clG.startAngleDeg = 0.0;
    clG.angularSpanDeg = 360.0;

    const auto rotaryPoses = generateLaminographyPoses(clG);
    ASSERT_EQ(static_cast<int>(rotaryPoses.size()), clG.totalFrames);
    clG.clTrajectoryMode = ClTrajectoryMode::PlanarCircular;
    const auto planarPoses = generateLaminographyPoses(clG);
    ASSERT_EQ(static_cast<int>(planarPoses.size()), clG.totalFrames);
    EXPECT_NEAR(planarPoses[0].srcMm[2], 180.0f, 1e-3f);
    EXPECT_NEAR(planarPoses[0].detCenterMm[2], -180.0f, 1e-3f);

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString csvPath = tmp.filePath(QStringLiteral("poses.csv"));
    {
        QFile f(csvPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream ts(&f);
        ts << "# srcX,srcY,srcZ,detX,detY,detZ,uX,uY,uZ,vX,vY,vZ\n";
        for (const auto &p : rotaryPoses) {
            ts << p.srcMm[0] << "," << p.srcMm[1] << "," << p.srcMm[2] << ","
               << p.detCenterMm[0] << "," << p.detCenterMm[1] << "," << p.detCenterMm[2] << ","
               << p.uVecMm[0] << "," << p.uVecMm[1] << "," << p.uVecMm[2] << ","
               << p.vVecMm[0] << "," << p.vVecMm[1] << "," << p.vVecMm[2] << "\n";
        }
    }
    std::vector<ModularViewPose> parsedPoses;
    QString csvErr;
    ASSERT_TRUE(loadModularPosesCsv(csvPath, &parsedPoses, &csvErr)) << csvErr.toStdString();
    ASSERT_EQ(parsedPoses.size(), rotaryPoses.size());

    // 2) Thin-plate 3D phantom (e.g. PCB solder via): bright feature at z=0 (2 mm thick), empty at z = +/-4 mm
    clG.clTrajectoryMode = ClTrajectoryMode::CustomModularPoses;
    clG.modularPoses = parsedPoses;
    const ReconRoiBox roi = {-14.0, 14.0, -14.0, 14.0, -5.0, 5.0};
    const int nx = roi.nx(clG.voxelWidthMm);
    const int ny = roi.ny(clG.voxelWidthMm);
    const int nz = roi.nz(clG.voxelHeightMm);
    const int zMid = nz / 2;
    std::vector<float> ph(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    for (int iz = std::max(0, zMid - 1); iz <= zMid; ++iz) {
        for (int iy = 0; iy < ny; ++iy) {
            const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * clG.voxelWidthMm;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * clG.voxelWidthMm;
                if (std::hypot(x - 3.0, y + 2.0) <= 3.0) {
                    ph[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] = 0.08f;
                }
            }
        }
    }

    const auto fp = be.forwardProjectVolume(clG, roi, ph, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    // FBP-CL
    clG.clAlgorithm = ClReconAlgorithm::Fbp;
    std::vector<float> recFbp;
    QString err;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(clG, roi, fp.projections, HardwareProfile::CpuOnly,
                                                    &recFbp, nullptr, &err))
        << err.toStdString();
    const double fbpInPlane = sliceRegionMean(recFbp, nx, ny, zMid, roi, clG.voxelWidthMm, 3.0, -2.0, 0.0, 2.5);
    const double fbpBg = sliceRegionMean(recFbp, nx, ny, zMid, roi, clG.voxelWidthMm, -8.0, 8.0, 0.0, 3.0);
    EXPECT_GT(fbpInPlane, fbpBg + 0.01);

    // Iterative OS-SART + TV
    clG.clAlgorithm = ClReconAlgorithm::OsSartTv;
    clG.clIterations = 8;
    clG.clTvStrength = 0.01;
    std::vector<float> recIter;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(clG, roi, fp.projections, HardwareProfile::CpuOnly,
                                                    &recIter, nullptr, &err))
        << err.toStdString();
    const double iterInPlane = sliceRegionMean(recIter, nx, ny, zMid, roi, clG.voxelWidthMm, 3.0, -2.0, 0.0, 2.5);
    const double iterOutPlane = sliceRegionMean(recIter, nx, ny, 0, roi, clG.voxelWidthMm, 3.0, -2.0, 0.0, 2.5);
    EXPECT_GT(iterInPlane, 0.035);
    EXPECT_LT(iterOutPlane, iterInPlane * 0.45);

    // 3) Single-slice (nz=1) OS-SART+TV must route safely to FBP-CL without 40x oblique-ray blowup
    ReconRoiBox oneSliceRoi = roi;
    oneSliceRoi.zMinMm = -0.5 * clG.voxelHeightMm;
    oneSliceRoi.zMaxMm = +0.5 * clG.voxelHeightMm;
    std::vector<float> recOneSlice;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(clG, oneSliceRoi, fp.projections, HardwareProfile::CpuOnly,
                                                    &recOneSlice, nullptr, &err))
        << err.toStdString();
    const double oneInPlane = sliceRegionMean(recOneSlice, nx, ny, 0, oneSliceRoi, clG.voxelWidthMm, 3.0, -2.0, 0.0, 2.5);
    EXPECT_NEAR(oneInPlane, fbpInPlane, std::max(1e-3, std::abs(fbpInPlane) * 0.15));

    // 4) Scheduler must keep CL OS-SART+TV as a single full-3D joint volume (never split across Z-slabs)
    const HardwareCaps hc = probeUnifiedHardwareCaps();
    HardwareOverrides smallSlabOv;
    smallSlabOv.overrideSlabNz = true;
    smallSlabOv.slabNz = 2;
    const HardwareSchedule clSched = computeUnifiedHardwareSchedule(
        hc, clG, roi, HardwareProfile::CpuOnly, smallSlabOv, OutputBitDepth::Float32, ReconBackendKind::LeapCpu);
    EXPECT_EQ(clSched.slabNz, roi.nz(clG.voxelWidthMm));

    // 5) Phoenix/Waygate .pca PlanarCT metadata parser
    const QString pcaPath = tmp.filePath(QStringLiteral("sample_cl.pca"));
    {
        QFile f(pcaPath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Text));
        QTextStream ts(&f);
        ts << "[Geometry]\nFDD=650.2\nFOD=93.52\ncx=517.01\ncy=490.51\nCalibValue=-33.65\nTilt=44.97\n"
           << "[CT]\nRotationSector=360\n"
           << "[Trajectory]\nPlanarCTObjHeight=2.32\n"
           << "[PlanarCTReco]\nROILowerHeight=-74\nROIUpperHeight=74\nROIWidthX=707\nROIWidthY=707\n"
           << "[Image]\nDimX=1000\nDimY=1000\nFreeRay=1992\n"
           << "[Detector]\nPixelsizeX=0.2\nPixelsizeY=0.2\n";
    }
    ReconGeometry pcaGeom;
    ReconRoiBox pcaRoi;
    bool pcaIsCl = false;
    QString pcaSummary;
    ASSERT_TRUE(parsePhoenixPcaGeometry(pcaPath, &pcaGeom, &pcaRoi, &pcaIsCl, &pcaSummary));
    EXPECT_TRUE(pcaIsCl);
    EXPECT_EQ(pcaGeom.modality, ReconModality::Laminography);
    EXPECT_NEAR(pcaGeom.clTiltAngleDeg, 44.97, 1e-3);
    EXPECT_NEAR(pcaGeom.uCorPx, 517.01 - 33.65, 1e-3);
    EXPECT_EQ(pcaGeom.darkFlat.airMode, AirFieldMode::FixedScalar);
    EXPECT_NEAR(pcaGeom.darkFlat.airFixedValue, 1992.0, 1e-3);
    EXPECT_NEAR(pcaRoi.centerZMm(), 2.32, 0.05);
}

TEST(CtReconTest, IntuitiveBhcAutoEstimateDualMaterialAndMetalArtifactReduction) {
    // 1) Verify intuitive BHC strength <-> monotonic poly mapping
    double cLo[3] = {}, cHi[3] = {};
    bhcStrengthToPolyCoeffs(25.0, cLo);
    bhcStrengthToPolyCoeffs(80.0, cHi);
    EXPECT_DOUBLE_EQ(cLo[0], 1.0);
    EXPECT_GT(cHi[1], cLo[1]);
    EXPECT_NEAR(bhcPolyCoeffsToStrengthPct(cHi), 80.0, 1e-3);

    // 2) Auto-BHC cupping optimizer on a beam-hardened uniform cylinder phantom
    const auto cylPh = makeCylinderAndOffCenterSpherePhantom(48, 360.0, 24, 72);
    // Build pure uniform cylinder volume (mu=0.04) so cupping is cleanly measurable
    std::vector<float> uniCyl(cylPh.volZyx.size(), 0.0f);
    for (int iz = 0; iz < cylPh.nz; ++iz) {
        const double z = cylPh.roi.zMinMm + (static_cast<double>(iz) + 0.5) * cylPh.geom.voxelHeightMm;
        for (int iy = 0; iy < cylPh.ny; ++iy) {
            const double y = cylPh.roi.yMinMm + (static_cast<double>(iy) + 0.5) * cylPh.geom.voxelWidthMm;
            for (int ix = 0; ix < cylPh.nx; ++ix) {
                const double x = cylPh.roi.xMinMm + (static_cast<double>(ix) + 0.5) * cylPh.geom.voxelWidthMm;
                if (std::hypot(x, y) <= 13.0 && std::abs(z) <= 6.0) {
                    uniCyl[(static_cast<std::size_t>(iz) * cylPh.ny + iy) * cylPh.nx + ix] = 0.045f;
                }
            }
        }
    }
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fpUni = be.forwardProjectVolume(cylPh.geom, cylPh.roi, uniCyl, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpUni.ok);
    std::vector<float> hardened = fpUni.projections;
    for (float &p : hardened) {
        const double x = static_cast<double>(std::max(0.0f, p));
        p = static_cast<float>(std::max(0.0, x - 0.14 * x * x));
    }

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString bhcDir = tmp.filePath(QStringLiteral("bhc_scan"));
    ASSERT_TRUE(writeSyntheticRvctDataset(bhcDir, cylPh.geom, hardened, 40000.0f));
    const auto bInfo = scanReconDataset(bhcDir);
    ASSERT_TRUE(bInfo.valid);
    ReconGeometry bGeom = bInfo.detectedGeometry;
    bGeom.darkFlat.airMode = AirFieldMode::FixedScalar;
    bGeom.darkFlat.airFixedValue = 40000.0;
    bGeom.darkFlat.perViewAirDriftNorm = false;
    DarkFlatCache bCache;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(bInfo, bGeom, &bCache, &err)) << err.toStdString();

    const AutoBhcEstimateResult autoRes = estimateAutoBhcStrength(
        bInfo, bGeom, cylPh.roi, bCache.darkPixels, bCache.airPixels, 0.0,
        HardwareProfile::CpuOnly, ReconBackendKind::LeapCpu);
    ASSERT_TRUE(autoRes.ok) << autoRes.errorText.toStdString();
    EXPECT_GT(autoRes.bestStrengthPct, 20.0);
    EXPECT_LT(autoRes.cuppingAfter, autoRes.cuppingBefore * 0.55);

    // 2b) Guard estimateAutoMetalThreshold against inverted clamp bounds (MSVC Debug assert regression)
    {
        std::vector<float> weakTail(1000, 1.0f);
        weakTail.back() = 2.7f; // matrixRef=1.5 -> lo=2.475 > hi=2.295; must fall back cleanly
        float threshWeak = 0.0f;
        EXPECT_FALSE(estimateAutoMetalThreshold(weakTail, &threshWeak));
        EXPECT_NEAR(threshWeak, 3.0f, 1e-4f);

        std::vector<float> strongTail(1000, 1.0f);
        strongTail.back() = 6.0f; // matrixRef=1.5 -> lo=2.475 < hi=5.10; strong metallic peak preserved
        float threshStrong = 0.0f;
        EXPECT_TRUE(estimateAutoMetalThreshold(strongTail, &threshStrong));
        EXPECT_GT(threshStrong, 2.475f);
        EXPECT_LT(threshStrong, 5.10f);
    }

    // 3) Dual-Material Iterative iBHC + FS-MAR & NMAR on a high-density metallic insert phantom
    std::vector<float> metalVol = uniCyl;
    for (int iz = 0; iz < cylPh.nz; ++iz) {
        const double z = cylPh.roi.zMinMm + (static_cast<double>(iz) + 0.5) * cylPh.geom.voxelHeightMm;
        for (int iy = 0; iy < cylPh.ny; ++iy) {
            const double y = cylPh.roi.yMinMm + (static_cast<double>(iy) + 0.5) * cylPh.geom.voxelWidthMm;
            for (int ix = 0; ix < cylPh.nx; ++ix) {
                const double x = cylPh.roi.xMinMm + (static_cast<double>(ix) + 0.5) * cylPh.geom.voxelWidthMm;
                if (std::abs(z) <= 5.5 && (std::hypot(x - 5.0, y) <= 2.2 || std::hypot(x + 5.0, y) <= 2.2)) {
                    metalVol[(static_cast<std::size_t>(iz) * cylPh.ny + iy) * cylPh.nx + ix] = 0.28f;
                }
            }
        }
    }
    const auto fpMetal = be.forwardProjectVolume(cylPh.geom, cylPh.roi, metalVol, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fpMetal.ok);
    // Inject severe metallic photon-starvation / beam-hardening corruption on high-attenuation rays
    std::vector<float> corruptMetal = fpMetal.projections;
    for (float &p : corruptMetal) {
        if (p > 1.25f) {
            p = 1.25f + 0.35f * (p - 1.25f);
        }
    }

    ReconRoiBox midRoi = cylPh.roi;
    midRoi.zMinMm = -0.5;
    midRoi.zMaxMm = 0.5;
    const int nx = midRoi.nx(cylPh.geom.voxelWidthMm);
    const int ny = midRoi.ny(cylPh.geom.voxelWidthMm);

    // Baseline without MAR
    std::vector<float> recNoMar;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(cylPh.geom, midRoi, corruptMetal, HardwareProfile::CpuOnly,
                                                    &recNoMar, nullptr, &err))
        << err.toStdString();
    const double stdNoMar = sliceRegionStdDev(recNoMar, nx, ny, 0, midRoi, cylPh.geom.voxelWidthMm, 0.0, 2.2);
    const double metalPeakNoMar = sliceRegionMean(recNoMar, nx, ny, 0, midRoi, cylPh.geom.voxelWidthMm, 5.0, 0.0, 0.0, 1.5);

    // Dual-Material Iterative iBHC smoke check
    ReconGeometry ibhcG = cylPh.geom;
    ibhcG.artifacts.bhc.enabled = true;
    ibhcG.artifacts.bhc.method = BeamHardeningMethod::DualMaterialIterative;
    ibhcG.artifacts.bhc.strengthPct = 60.0;
    ibhcG.artifacts.bhc.dualAutoThreshold = true;
    ibhcG.artifacts.bhc.dualIterations = 2;
    std::vector<float> recIbhc;
    ASSERT_TRUE(be.reconstructVolumeFromProjections(ibhcG, midRoi, corruptMetal, HardwareProfile::CpuOnly,
                                                    &recIbhc, nullptr, &err))
        << err.toStdString();
    EXPECT_EQ(recIbhc.size(), recNoMar.size());

    // FS-MAR & NMAR with automatic metal detection
    for (MetalArtifactMethod m : {MetalArtifactMethod::Nmar, MetalArtifactMethod::FsMar}) {
        ReconGeometry marG = cylPh.geom;
        marG.artifacts.mar.enabled = true;
        marG.artifacts.mar.method = m;
        marG.artifacts.mar.autoThreshold = true;
        marG.artifacts.mar.strengthPct = 90.0;
        marG.artifacts.mar.dilationPx = 2;
        std::vector<float> recMar;
        ASSERT_TRUE(be.reconstructVolumeFromProjections(marG, midRoi, corruptMetal, HardwareProfile::CpuOnly,
                                                        &recMar, nullptr, &err))
            << err.toStdString();
        const double stdMar = sliceRegionStdDev(recMar, nx, ny, 0, midRoi, cylPh.geom.voxelWidthMm, 0.0, 2.2);
        const double metalPeak = sliceRegionMean(recMar, nx, ny, 0, midRoi, cylPh.geom.voxelWidthMm, 5.0, 0.0, 0.0, 1.5);
        EXPECT_LT(stdMar, stdNoMar * 0.72) << "MAR should noticeably suppress inter-metal streak std-dev";
        EXPECT_GT(metalPeak, metalPeakNoMar * 0.90) << "MAR must re-insert original bright metal core";
    }
}

TEST(CtReconTest, CbctOrthogonalScoutsMatchLeapAxesVCenterCorAndShortScan) {
    // Regression test for LEAP parameters::set_angles() -90 deg convention:
    // Place an asymmetric off-center block at X=[+6,+14], Y=[-13,-5], Z=[+1,+9] (distinct signs/offsets!)
    // and verify 4-angle scouts, live COR realignment, vCenterPx vertical alignment, auto-ROI, and zero-clip recon.
    auto makeOffCenterBlockPhantom = [](ReconGeometry *outGeom, ReconRoiBox *outFullRoi,
                                        std::vector<float> *outVol, double vCenterPx, double uCorPx,
                                        RotationDirection rotDir, double spanDeg, int numAngles) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.detRows = 64;
        g.detCols = 64;
        g.pixelWidthMm = 1.6;
        g.pixelHeightMm = 1.6;
        g.voxelWidthMm = 1.0;
        g.voxelHeightMm = 1.0;
        g.sodMm = 160.0;
        g.sddMm = 320.0;
        g.totalFrames = numAngles;
        g.startAngleDeg = 0.0;
        g.angularSpanDeg = spanDeg;
        g.rotationDir = rotDir;
        g.uCorPx = uCorPx;
        g.vCenterPx = vCenterPx;
        g.verticalFlip = true;
        g.rawHeaderBytes = 0;
        g.rawBigEndian = false;
        g.darkFlat.airMode = AirFieldMode::FixedScalar;
        g.darkFlat.airFixedValue = 20000.0;
        g.darkFlat.perViewAirDriftNorm = false;

        ReconRoiBox fullRoi{-24.0, 24.0, -24.0, 24.0, -16.0, 16.0};
        const int nx = fullRoi.nx(g.voxelWidthMm);
        const int ny = fullRoi.ny(g.voxelWidthMm);
        const int nz = fullRoi.nz(g.voxelHeightMm);
        std::vector<float> vol(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
        const double x0 = fullRoi.centerXMm() - 0.5 * static_cast<double>(nx - 1) * g.voxelWidthMm;
        const double y0 = fullRoi.centerYMm() - 0.5 * static_cast<double>(ny - 1) * g.voxelWidthMm;
        const double z0 = fullRoi.centerZMm() - 0.5 * static_cast<double>(nz - 1) * g.voxelHeightMm;
        for (int iz = 0; iz < nz; ++iz) {
            const double z = z0 + static_cast<double>(iz) * g.voxelHeightMm;
            if (z < 1.0 || z > 9.0) continue;
            for (int iy = 0; iy < ny; ++iy) {
                const double y = y0 + static_cast<double>(iy) * g.voxelWidthMm;
                if (y < -13.0 || y > -5.0) continue;
                for (int ix = 0; ix < nx; ++ix) {
                    const double x = x0 + static_cast<double>(ix) * g.voxelWidthMm;
                    if (x >= 6.0 && x <= 14.0) {
                        vol[(static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx + ix] = 0.08f;
                    }
                }
            }
        }
        *outGeom = g;
        *outFullRoi = fullRoi;
        *outVol = std::move(vol);
    };

    auto writeRawFrames = [](const QString &dir, const ReconGeometry &g, const std::vector<float> &proj) {
        QDir().mkpath(dir);
        ReconDatasetInfo info;
        info.valid = true;
        info.directory = dir;
        info.format = ProjectionFormat::RawBinary;
        info.inferredModality = ReconModality::ConeBeam;
        info.detectedGeometry = g;
        const std::size_t stride = static_cast<std::size_t>(g.detRows) * g.detCols;
        std::vector<float> raw(stride);
        for (int v = 0; v < g.totalFrames; ++v) {
            const float *p = proj.data() + static_cast<std::size_t>(v) * stride;
            for (int r = 0; r < g.detRows; ++r) {
                const int dstR = g.verticalFlip ? (g.detRows - 1 - r) : r;
                for (int c = 0; c < g.detCols; ++c) {
                    const float att = std::max(0.0f, p[static_cast<std::size_t>(r) * g.detCols + c]);
                    raw[static_cast<std::size_t>(dstR) * g.detCols + c] = 20000.0f * std::exp(-att);
                }
            }
            const QString fp = QDir(dir).filePath(QStringLiteral("proj_%1.raw").arg(v, 4, 10, QLatin1Char('0')));
            QFile f(fp);
            EXPECT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            EXPECT_EQ(f.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(stride * sizeof(float))),
                      static_cast<qint64>(stride * sizeof(float)));
            info.framePaths.push_back(fp);
        }
        return info;
    };

    auto scoutCentroidMm = [](const OrthogonalScoutResult &sc, const std::vector<float> &img) -> std::pair<double, double> {
        double sumW = 0.0, sumU = 0.0, sumZ = 0.0;
        for (int r = 0; r < sc.height; ++r) {
            const double z = sc.zMaxMm - (static_cast<double>(r) + 0.5) * sc.mmPerPxZ;
            for (int c = 0; c < sc.width; ++c) {
                const float v = img[static_cast<std::size_t>(r) * sc.width + c];
                if (v > 0.08f) {
                    const double u = sc.uMinMm + (static_cast<double>(c) + 0.5) * sc.mmPerPxU;
                    sumW += v;
                    sumU += v * u;
                    sumZ += v * z;
                }
            }
        }
        return (sumW > 1e-6) ? std::make_pair(sumU / sumW, sumZ / sumW) : std::make_pair(1e9, 1e9);
    };

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    LeapReconBackend be(/*forceCpu=*/true);

    // Case A: Full 360 CW with shifted uCorPx=33.5 and shifted vCenterPx=28.5
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 28.5, 33.5, RotationDirection::Clockwise, 360.0, 72);
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_cw")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok) << sc.errorText.toStdString();
        EXPECT_EQ(sc.frontPrimaryAngleDeg, 90);
        EXPECT_EQ(sc.frontOppositeAngleDeg, 270);
        EXPECT_EQ(sc.sidePrimaryAngleDeg, 0);
        EXPECT_EQ(sc.sideOppositeAngleDeg, 180);
        EXPECT_DOUBLE_EQ(sc.effectiveShiftSignFront(), +1.0);
        EXPECT_DOUBLE_EQ(sc.effectiveShiftSignBack(), -1.0);
        EXPECT_DOUBLE_EQ(sc.effectiveShiftSignSidePrimary(), +1.0);
        EXPECT_DOUBLE_EQ(sc.effectiveShiftSignSideOpposite(), -1.0);

        const auto [y0, zY0] = scoutCentroidMm(sc, sc.front0Deg);
        const auto [y1, zY1] = scoutCentroidMm(sc, sc.back180Deg);
        const auto [x0, zX0] = scoutCentroidMm(sc, sc.side90Deg);
        const auto [x1, zX1] = scoutCentroidMm(sc, sc.side270Deg);
        EXPECT_NEAR(y0, -9.0, 2.0);
        EXPECT_NEAR(y1, -9.0, 2.0);
        EXPECT_NEAR(x0, +10.0, 2.0);
        EXPECT_NEAR(x1, +10.0, 2.0);
        EXPECT_NEAR(zY0, +5.0, 2.0);
        EXPECT_NEAR(zY1, +5.0, 2.0);
        EXPECT_NEAR(zX0, +5.0, 2.0);
        EXPECT_NEAR(zX1, +5.0, 2.0);

        // Auto-ROI from 4-angle scout must fully enclose the off-center block with zero clipping on recon!
        const ReconRoiBox autoRoi = computeExpandedFourAngleRoi(sc, fullRoi, g.uCorPx, 0.05, 0.05, nullptr, &g);
        EXPECT_LE(autoRoi.xMinMm, 6.0);
        EXPECT_GE(autoRoi.xMaxMm, 14.0);
        EXPECT_LE(autoRoi.yMinMm, -13.0);
        EXPECT_GE(autoRoi.yMaxMm, -5.0);
        EXPECT_LE(autoRoi.zMinMm, 1.0);
        EXPECT_GE(autoRoi.zMaxMm, 9.0);

        std::vector<float> recVol;
        QString err;
        ASSERT_TRUE(be.reconstructVolumeFromProjections(g, autoRoi, fp.projections, HardwareProfile::CpuOnly,
                                                        &recVol, nullptr, &err))
            << err.toStdString();
        const int rnx = autoRoi.nx(g.voxelWidthMm);
        const int rny = autoRoi.ny(g.voxelWidthMm);
        const int rnz = autoRoi.nz(g.voxelHeightMm);
        const double rx0 = autoRoi.centerXMm() - 0.5 * static_cast<double>(rnx - 1) * g.voxelWidthMm;
        const double ry0 = autoRoi.centerYMm() - 0.5 * static_cast<double>(rny - 1) * g.voxelWidthMm;
        const double rz0 = autoRoi.centerZMm() - 0.5 * static_cast<double>(rnz - 1) * g.voxelHeightMm;
        double inSum = 0.0;
        int inCnt = 0;
        for (int iz = 0; iz < rnz; ++iz) {
            const double z = rz0 + iz * g.voxelHeightMm;
            if (z < 2.5 || z > 7.5) continue;
            for (int iy = 0; iy < rny; ++iy) {
                const double y = ry0 + iy * g.voxelWidthMm;
                if (y < -11.5 || y > -6.5) continue;
                for (int ix = 0; ix < rnx; ++ix) {
                    const double x = rx0 + ix * g.voxelWidthMm;
                    if (x >= 7.5 && x <= 12.5) {
                        inSum += recVol[(static_cast<std::size_t>(iz) * rny + static_cast<std::size_t>(iy)) * rnx + ix];
                        ++inCnt;
                    }
                }
            }
        }
        ASSERT_GT(inCnt, 50);
        EXPECT_GT(inSum / static_cast<double>(inCnt), 0.055)
            << "Off-center block inside scout-derived ROI must reconstruct without clipping";

        // Live COR realignment test: build scouts with intentionally offset COR (+4 px), then apply true COR
        ReconGeometry gBadCor = g;
        gBadCor.uCorPx = g.uCorPx + 4.0;
        const OrthogonalScoutResult scBad = be.buildOrthogonalScouts(info, gBadCor, {}, air);
        ASSERT_TRUE(scBad.ok);
        const ReconRoiBox realignedRoi = computeExpandedFourAngleRoi(scBad, fullRoi, g.uCorPx, 0.05, 0.05, nullptr, &g);
        EXPECT_LE(realignedRoi.xMinMm, 6.0);
        EXPECT_GE(realignedRoi.xMaxMm, 14.0);
        EXPECT_LE(realignedRoi.yMinMm, -13.0);
        EXPECT_GE(realignedRoi.yMaxMm, -5.0);
    }

    // Case B: Full 360 CCW must preserve exact +X / +Y axes
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 31.5, 31.5, RotationDirection::CounterClockwise, 360.0, 72);
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_ccw")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        const auto [y0, zY0] = scoutCentroidMm(sc, sc.front0Deg);
        const auto [x0, zX0] = scoutCentroidMm(sc, sc.side90Deg);
        EXPECT_NEAR(y0, -9.0, 2.0);
        EXPECT_NEAR(x0, +10.0, 2.0);
        EXPECT_NEAR(zY0, +5.0, 2.0);
        EXPECT_NEAR(zX0, +5.0, 2.0);
    }

    // Case C: Short scan (0..210 deg) lacks 270 deg (>15 deg error) -> back180Deg must be omitted cleanly
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 31.5, 31.5, RotationDirection::Clockwise, 210.0, 42);
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_short")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        EXPECT_FALSE(sc.front0Deg.empty());
        EXPECT_TRUE(sc.back180Deg.empty());
        EXPECT_FALSE(sc.side90Deg.empty());
        EXPECT_FALSE(sc.side270Deg.empty());
    }

    // Case D: TX-offset scan (tau = +6.0 mm) must align both opposite views identically without 2*tau split
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 31.5, 31.5, RotationDirection::Clockwise, 360.0, 72);
        g.txOffset.enabled = true;
        g.txOffset.txCenterMm = 0.0;
        g.txOffset.txActualMm = 6.0;
        g.txOffset.txSignToDetectorU = 1;
        g.offsetScan = true;
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_tx_tau")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        const auto [y0, zY0] = scoutCentroidMm(sc, sc.front0Deg);
        const auto [y1, zY1] = scoutCentroidMm(sc, sc.back180Deg);
        const auto [x0, zX0] = scoutCentroidMm(sc, sc.side90Deg);
        const auto [x1, zX1] = scoutCentroidMm(sc, sc.side270Deg);
        EXPECT_NEAR(y0, -9.0, 2.0);
        EXPECT_NEAR(y1, -9.0, 2.0);
        EXPECT_NEAR(x0, +10.0, 2.0);
        EXPECT_NEAR(x1, +10.0, 2.0);
        EXPECT_NEAR(zY0, +5.0, 2.0);
        EXPECT_NEAR(zY1, +5.0, 2.0);
        EXPECT_NEAR(zX0, +5.0, 2.0);
        EXPECT_NEAR(zX1, +5.0, 2.0);
    }

    // Case E: Short scan CCW (0..-205 deg, 210 deg/42 frames) -> 90 deg is 65 deg off and MUST be omitted;
    // valid 270 deg mirrored view alone must drive Y-Z centroid & auto-ROI without oblique contamination.
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 33.5, 28.5, RotationDirection::CounterClockwise, 210.0, 42);
        // Mirror block X -> (-10, -9, +5) mm to match exact reviewer short-scan CCW case
        const int nx = fullRoi.nx(g.voxelWidthMm);
        const int ny = fullRoi.ny(g.voxelWidthMm);
        const int nz = fullRoi.nz(g.voxelHeightMm);
        std::vector<float> volMirror(vol.size(), 0.0f);
        for (int iz = 0; iz < nz; ++iz) {
            for (int iy = 0; iy < ny; ++iy) {
                for (int ix = 0; ix < nx; ++ix) {
                    const std::size_t srcIdx = (static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx + ix;
                    const std::size_t dstIdx = (static_cast<std::size_t>(iz) * ny + static_cast<std::size_t>(iy)) * nx + (nx - 1 - ix);
                    volMirror[dstIdx] = vol[srcIdx];
                }
            }
        }
        const auto fp = be.forwardProjectVolume(g, fullRoi, volMirror, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_short_ccw")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        EXPECT_TRUE(sc.front0Deg.empty()) << "Oblique 155 deg frame must not be mislabeled as 90 deg primary";
        EXPECT_FALSE(sc.back180Deg.empty()) << "Valid 270 deg opposite frame must be kept";
        EXPECT_FALSE(sc.side90Deg.empty());
        EXPECT_FALSE(sc.side270Deg.empty());
        const auto [yOpp, zOpp] = scoutCentroidMm(sc, sc.back180Deg);
        EXPECT_NEAR(yOpp, -9.0, 1.8);
        EXPECT_NEAR(zOpp, +5.0, 1.8);
        const ReconRoiBox autoRoi = computeExpandedFourAngleRoi(sc, fullRoi, g.uCorPx, 0.05, 0.05, nullptr, &g);
        EXPECT_LE(autoRoi.yMinMm, -12.5);
        EXPECT_GE(autoRoi.yMaxMm, -5.5);
        EXPECT_LT(autoRoi.yMaxMm, 0.0) << "Oblique 155 deg frame must not pull auto-ROI yMax into positive Y";
        EXPECT_LE(autoRoi.xMinMm, -13.0);
        EXPECT_GE(autoRoi.xMaxMm, -7.0);
    }

    // Case E: Non-zero start angle (45 deg CW, 210 deg/42 frames -> covers 90 & 180, misses 0 & 270)
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 33.5, 28.5, RotationDirection::Clockwise, 210.0, 42);
        g.startAngleDeg = 45.0;
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_nonzero_start")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        EXPECT_FALSE(sc.front0Deg.empty());  // 90 deg covered
        EXPECT_TRUE(sc.back180Deg.empty());  // 270 deg missing
        EXPECT_TRUE(sc.side90Deg.empty());   // 0 deg missing
        EXPECT_FALSE(sc.side270Deg.empty()); // 180 deg covered
        const ReconRoiBox autoRoi = computeExpandedFourAngleRoi(sc, fullRoi, g.uCorPx, 0.05, 0.05, nullptr, &g);
        EXPECT_LE(autoRoi.xMinMm, 6.5);
        EXPECT_GE(autoRoi.xMaxMm, 13.5);
        EXPECT_LE(autoRoi.yMinMm, -12.5);
        EXPECT_GE(autoRoi.yMaxMm, -5.5);
    }

    // Case F: Irregular angle table missing entire Y-Z axis -> degrade & disable pseudo-orthogonal auto-ROI
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 31.5, 31.5, RotationDirection::Clockwise, 240.0, 6);
        g.anglesDeg = {0.0, 4.0, 178.0, 183.0, 215.0, 225.0};
        g.totalFrames = 6;
        g.projsPerTurn = 6;
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_irregular")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        ASSERT_TRUE(sc.ok);
        EXPECT_TRUE(sc.front0Deg.empty());
        EXPECT_TRUE(sc.back180Deg.empty());
        EXPECT_FALSE(sc.side90Deg.empty());
        EXPECT_FALSE(sc.side270Deg.empty());
        // Missing Y-Z axis must disable pseudo-orthogonal auto framing and fall back to expanded fullRoi
        const ReconRoiBox degradedRoi = computeExpandedFourAngleRoi(sc, fullRoi, g.uCorPx, 0.0, 0.0, nullptr, &g);
        EXPECT_LE(degradedRoi.yMinMm, fullRoi.yMinMm);
        EXPECT_GE(degradedRoi.yMaxMm, fullRoi.yMaxMm);
    }

    // Case G: Limited-angle arc missing all 4 cardinal axes -> buildOrthogonalScouts degrades with ok=false
    {
        ReconGeometry g;
        ReconRoiBox fullRoi;
        std::vector<float> vol;
        makeOffCenterBlockPhantom(&g, &fullRoi, &vol, 31.5, 31.5, RotationDirection::Clockwise, 40.0, 5);
        g.anglesDeg = {25.0, 35.0, 45.0, 55.0, 65.0};
        g.totalFrames = 5;
        g.projsPerTurn = 5;
        const auto fp = be.forwardProjectVolume(g, fullRoi, vol, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);
        const ReconDatasetInfo info = writeRawFrames(tmp.filePath(QStringLiteral("cbct_all_missing")), g, fp.projections);
        const std::vector<float> air(static_cast<std::size_t>(g.detRows) * g.detCols, 20000.0f);
        const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
        EXPECT_FALSE(sc.ok);
        EXPECT_FALSE(sc.errorText.isEmpty());
    }
}

TEST(CtReconTest, SingleRowFanBeamMultiFrameScoutsNonEmptyAndLocalized) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());

    ReconGeometry g;
    g.modality = ReconModality::FanBeam;
    g.fanInputLayout = FanInputLayout::MultiFrameSequence;
    g.sodMm = 160.0;
    g.sddMm = 320.0;
    g.detRows = 1;
    g.detCols = 64;
    g.pixelWidthMm = 1.6;
    g.pixelHeightMm = 1.6;
    g.voxelWidthMm = 0.8;
    g.voxelHeightMm = 0.8;
    g.uCorPx = 31.5;
    g.vCenterPx = 0.0;
    g.totalFrames = 4;
    g.projsPerTurn = 4;
    g.anglesDeg = {0.0, 90.0, 180.0, 270.0};
    g.darkFlat.airMode = AirFieldMode::FixedScalar;
    g.darkFlat.airFixedValue = 20000.0;
    g.darkFlat.perViewAirDriftNorm = false;

    const float airVal = 20000.0f;
    const float objVal = airVal * std::exp(-1.0f);
    ReconDatasetInfo info;
    info.valid = true;
    info.directory = tmp.path();
    info.format = ProjectionFormat::RawBinary;
    info.inferredModality = ReconModality::FanBeam;
    g.forceRawBinary = true;
    g.rawPixelType = RawProjectionPixelType::Float32;
    g.rawHeaderBytes = 0;

    // Place signal asymmetrically at cols 36..43 (+4..+11 px from uCor=31.5) to verify horizontal localization & mirroring
    for (int f = 0; f < 4; ++f) {
        std::vector<float> frame(64, airVal);
        for (int c = 36; c <= 43; ++c) frame[static_cast<std::size_t>(c)] = objVal;
        const QString fp = tmp.filePath(QStringLiteral("fan_%1.raw").arg(f, 3, 10, QLatin1Char('0')));
        QFile file(fp);
        ASSERT_TRUE(file.open(QIODevice::WriteOnly));
        ASSERT_EQ(file.write(reinterpret_cast<const char *>(frame.data()),
                             static_cast<qint64>(frame.size() * sizeof(float))),
                  static_cast<qint64>(frame.size() * sizeof(float)));
        info.framePaths.push_back(fp);
    }
    info.detectedGeometry = g;

    const std::vector<float> air(64, airVal);
    LeapReconBackend be(/*forceCpu=*/true);
    const OrthogonalScoutResult sc = be.buildOrthogonalScouts(info, g, {}, air);
    ASSERT_TRUE(sc.ok) << sc.errorText.toStdString();
    ASSERT_EQ(sc.width, 64);
    ASSERT_GE(sc.height, 64);

    auto measureMaxAndUMm = [&](const std::vector<float> &img) -> std::pair<float, double> {
        float mx = 0.0f;
        double sumW = 0.0;
        double sumU = 0.0;
        for (int r = 0; r < sc.height; ++r) {
            for (int c = 0; c < sc.width; ++c) {
                const float v = img[static_cast<std::size_t>(r) * sc.width + c];
                if (v > mx) mx = v;
                if (v > 0.25f) {
                    const double uMm = sc.uMinMm + (static_cast<double>(c) + 0.5) * sc.mmPerPxU;
                    sumW += v;
                    sumU += v * uMm;
                }
            }
        }
        return {mx, (sumW > 1e-6) ? (sumU / sumW) : 0.0};
    };

    const double expectedAbsUMm = (39.5 - 31.5) * (g.pixelWidthMm / g.magnification()); // +8 * 0.8 = +6.4 mm
    const auto [maxFP, uFP] = measureMaxAndUMm(sc.front0Deg);
    const auto [maxFO, uFO] = measureMaxAndUMm(sc.back180Deg);
    const auto [maxSP, uSP] = measureMaxAndUMm(sc.side90Deg);
    const auto [maxSO, uSO] = measureMaxAndUMm(sc.side270Deg);
    EXPECT_GT(maxFP, 0.9f);
    EXPECT_GT(maxFO, 0.9f);
    EXPECT_GT(maxSP, 0.9f);
    EXPECT_GT(maxSO, 0.9f);
    EXPECT_NEAR(uFP, +expectedAbsUMm, 0.6);
    EXPECT_NEAR(uFO, -expectedAbsUMm, 0.6);
    EXPECT_NEAR(uSP, +expectedAbsUMm, 0.6);
    EXPECT_NEAR(uSO, -expectedAbsUMm, 0.6);
}

TEST(CtReconTest, ScanReconDatasetIgnoresConfigTsk) {
    const auto ph = makeCylinderAndOffCenterSpherePhantom(12, 360.0, 16, 32);
    LeapReconBackend be(/*forceCpu=*/true);
    const auto fp = be.forwardProjectVolume(ph.geom, ph.roi, ph.volZyx, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("Projection Data"));
    ASSERT_TRUE(writeSyntheticRvctDataset(projDir, ph.geom, fp.projections, 40000.0f));

    // Place a companion config.tsk in parent root with Rotation Direction=1, Rotation Center=5.5, BHC=0.5
    QFile tsk(tmp.filePath(QStringLiteral("config.tsk")));
    ASSERT_TRUE(tsk.open(QIODevice::WriteOnly | QIODevice::Truncate));
    tsk.write("[FDK Reconstruction Parameter]/nRotation Center=5/n\n"
              "Rotation Direction=1\n"
              "Rotation Center=5.5\n"
              "[Pre-processing FDK Parameters]\n"
              "Beam Hardening Coefficient=0.5\n");
    tsk.close();

    const ReconDatasetInfo info = scanReconDataset(projDir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    EXPECT_EQ(info.detectedGeometry.rotationDir, RotationDirection::Clockwise);
    EXPECT_NEAR(info.detectedGeometry.uCorPx, 0.5 * static_cast<double>(ph.geom.detCols - 1), 1e-4);
    EXPECT_NEAR(info.detectedGeometry.artifacts.bhc.polyCoeffs[1], 0.0, 1e-6);
    EXPECT_FALSE(info.metadataSourceSummary.contains(QStringLiteral("config.tsk"), Qt::CaseInsensitive));
}

TEST(CtReconTest, RvctAsymmetricVerticalCropParsesVCenterAndReconstructsAccurately) {
    // Build a 32x32 full-detector CBCT geometry with an off-axis, off-midplane sphere at (x=+8mm, y=0, z=+8mm)
    const int numViews = 36;
    const int fullRows = 32;
    const int detCols = 32;
    const int cropTop = 1;
    const int cropBottom = 11;
    const int croppedRows = fullRows - cropTop - cropBottom; // 20 rows (asymmetric: bottom cropped 10 px more -> 5 px shift)

    ReconGeometry fullGeom;
    fullGeom.modality = ReconModality::ConeBeam;
    fullGeom.sodMm = 120.0;
    fullGeom.sddMm = 240.0;
    fullGeom.pixelWidthMm = 2.0;
    fullGeom.pixelHeightMm = 2.0;
    fullGeom.voxelWidthMm = 1.0;
    fullGeom.voxelHeightMm = 1.0;
    fullGeom.detRows = fullRows;
    fullGeom.detCols = detCols;
    fullGeom.uCorPx = 0.5 * (detCols - 1);
    fullGeom.vCenterPx = 0.5 * (fullRows - 1); // 15.5
    fullGeom.totalFrames = numViews;
    fullGeom.startAngleDeg = 0.0;
    fullGeom.angularSpanDeg = 360.0;
    fullGeom.verticalFlip = true;

    ReconRoiBox fullRoi{-16.0, 16.0, -16.0, 16.0, -16.0, 16.0};
    const int nx = fullRoi.nx(1.0);
    const int ny = fullRoi.ny(1.0);
    const int nz = fullRoi.nz(1.0);
    std::vector<float> vol(static_cast<std::size_t>(nx) * ny * nz, 0.0f);
    for (int iz = 0; iz < nz; ++iz) {
        const double z = fullRoi.zMinMm + (iz + 0.5);
        for (int iy = 0; iy < ny; ++iy) {
            const double y = fullRoi.yMinMm + (iy + 0.5);
            for (int ix = 0; ix < nx; ++ix) {
                const double x = fullRoi.xMinMm + (ix + 0.5);
                const double dx = x - 8.0, dy = y - 0.0, dz = z - 8.0;
                if (dx * dx + dy * dy + dz * dz <= 2.2 * 2.2) {
                    vol[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] = 0.05f;
                }
            }
        }
    }

    LeapReconBackend be(/*forceCpu=*/true);
    const auto fp = be.forwardProjectVolume(fullGeom, fullRoi, vol, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    // Crop projections asymmetrically in raw detector order (raw row 0 = +Z top = flipped row fullRows-1):
    // keeping raw rows [cropTop, fullRows - cropBottom - 1] corresponds to flipped rows [cropBottom, fullRows - cropTop - 1].
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("Projection Data"));
    ASSERT_TRUE(QDir().mkpath(projDir));
    const double i0 = 40000.0;
    for (int v = 0; v < numViews; ++v) {
        QByteArray hdr(256, '\0');
        auto putF32 = [&](int idx, float val) {
            std::uint32_t u = 0;
            std::memcpy(&u, &val, 4);
            qToLittleEndian<quint32>(u, reinterpret_cast<uchar *>(hdr.data() + idx * 4));
        };
        auto putU32 = [&](int idx, std::uint32_t val) {
            qToLittleEndian<quint32>(val, reinterpret_cast<uchar *>(hdr.data() + idx * 4));
        };
        putF32(17, static_cast<float>(fullGeom.sodMm));
        putF32(18, static_cast<float>(fullGeom.sddMm));
        putF32(20, static_cast<float>(fullGeom.voxelWidthMm));
        putF32(21, static_cast<float>(fullGeom.pixelWidthMm));
        putU32(22, static_cast<std::uint32_t>(detCols));
        putU32(23, static_cast<std::uint32_t>(croppedRows));
        putF32(26, static_cast<float>(cropTop));
        putF32(27, static_cast<float>(cropBottom));
        putU32(29, static_cast<std::uint32_t>(fullRows));
        putF32(33, 0.5f * static_cast<float>(fullRows)); // 16.0 (1/2-count convention)
        putF32(34, 0.0f);
        putU32(37, static_cast<std::uint32_t>(numViews));
        putF32(41, static_cast<float>((0.5 * fullRows - cropTop) * fullGeom.voxelHeightMm));
        putF32(42, static_cast<float>((croppedRows - (0.5 * fullRows - cropTop)) * fullGeom.voxelHeightMm));
        putU32(51, static_cast<std::uint32_t>(numViews));

        std::vector<float> rawFrame(static_cast<std::size_t>(croppedRows) * detCols, static_cast<float>(i0));
        for (int rawR = 0; rawR < croppedRows; ++rawR) {
            const int fullRawR = cropTop + rawR;
            const int fullFlippedR = fullRows - 1 - fullRawR;
            const float *srcRow = fp.projections.data() +
                                  (static_cast<std::size_t>(v) * fullRows + fullFlippedR) * detCols;
            float *dstRow = rawFrame.data() + static_cast<std::size_t>(rawR) * detCols;
            for (int c = 0; c < detCols; ++c) {
                dstRow[c] = static_cast<float>(i0 * std::exp(-static_cast<double>(srcRow[c])));
            }
        }
        QFile f(QDir(projDir).filePath(QStringLiteral("proj_%1.rvct").arg(v, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(hdr), 256);
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(rawFrame.data()),
                          static_cast<qint64>(rawFrame.size() * sizeof(float))),
                  static_cast<qint64>(rawFrame.size() * sizeof(float)));
    }

    // 1. Verify scanReconDataset restores exact flipped vCenterPx = (20-1) - (15.5 - 1) = 4.5 (NOT naive 9.5)
    //    and anchors suggestedRoi Z asymmetrically around the true optical midplane.
    const ReconDatasetInfo info = scanReconDataset(projDir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    EXPECT_NEAR(info.detectedGeometry.vCenterPx, 4.5, 1e-4);
    EXPECT_NEAR(info.detectedGeometry.uCorPx, 0.5 * (detCols - 1), 1e-4);
    EXPECT_GT(info.suggestedRoi.centerZMm(), 4.5);

    // 2. Verify Case B fallback (only idx41/idx42 populated, fullRows=0) yields the exact same vCenterPx = 4.5.
    {
        QTemporaryDir tmp2;
        ASSERT_TRUE(tmp2.isValid());
        const QString p0 = QDir(projDir).filePath(QStringLiteral("proj_0000.rvct"));
        QFile src(p0);
        ASSERT_TRUE(src.open(QIODevice::ReadOnly));
        QByteArray bytes = src.readAll();
        src.close();
        for (int idx : {26, 27, 29, 33}) {
            qToLittleEndian<quint32>(0u, reinterpret_cast<uchar *>(bytes.data() + idx * 4));
        }
        QFile dst(tmp2.filePath(QStringLiteral("proj_0000.rvct")));
        ASSERT_TRUE(dst.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(dst.write(bytes), bytes.size());
        dst.close();
        QFile dst2(tmp2.filePath(QStringLiteral("proj_0001.rvct")));
        ASSERT_TRUE(dst2.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(dst2.write(bytes), bytes.size());
        dst2.close();
        const ReconDatasetInfo info2 = scanReconDataset(tmp2.path());
        ASSERT_TRUE(info2.valid) << info2.errorText.toStdString();
        EXPECT_NEAR(info2.detectedGeometry.vCenterPx, 4.5, 1e-4);
    }

    // 3. Reconstruct z=+8mm with parsed vCenterPx=6.5 vs wrong naive vCenterPx=9.5 and confirm sphere peak recovery.
    ReconGeometry parsedGeom = info.detectedGeometry;
    parsedGeom.darkFlat.airMode = AirFieldMode::FixedScalar;
    parsedGeom.darkFlat.airFixedValue = i0;
    DarkFlatCache df;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(info, parsedGeom, &df, &err)) << err.toStdString();

    const ReconSliceResult slGood = be.reconstructSingleSlice(
        info, parsedGeom, fullRoi, df.darkPixels, df.airPixels, 8.0, HardwareProfile::CpuOnly);
    ASSERT_TRUE(slGood.ok) << slGood.errorText.toStdString();

    ReconGeometry naiveGeom = parsedGeom;
    naiveGeom.vCenterPx = 0.5 * (croppedRows - 1); // wrong 9.5
    const ReconSliceResult slWrong = be.reconstructSingleSlice(
        info, naiveGeom, fullRoi, df.darkPixels, df.airPixels, 8.0, HardwareProfile::CpuOnly);
    ASSERT_TRUE(slWrong.ok) << slWrong.errorText.toStdString();

    const int sx = std::clamp(static_cast<int>(std::floor(8.0 - fullRoi.xMinMm)), 0, slGood.width - 1);
    const int sy = std::clamp(static_cast<int>(std::floor(0.0 - fullRoi.yMinMm)), 0, slGood.height - 1);
    const float goodVal = slGood.pixels[static_cast<std::size_t>(sy) * slGood.width + sx];
    const float wrongVal = slWrong.pixels[static_cast<std::size_t>(sy) * slWrong.width + sx];
    EXPECT_GT(goodVal, 0.030f);
    EXPECT_GT(goodVal, wrongVal * 2.0f);
}

TEST(CtReconTest, HeaderlessCroppedTiffCalibratesVCenterAndWideCor) {
    // Forward-project a 3D tilted-ring phantom (strong dr/dz != 0 on both lower & upper halves) onto a
    // 64x64 cone-beam detector (3x magnification, realistic ~12 deg cone angle), then crop BOTH
    // horizontally (cropL=12, cropR=2 -> 50 cols, true uCor = 31.5 - 12 = 19.5 vs naive 24.5) and
    // vertically (cropT=2, cropB=18 -> 44 rows, true flipped vCenterPx = 43 - (31.5 - 2) = 13.5 vs naive 21.5)
    // and write as headerless Float32 RAW with ZERO metadata file!
    const int numViews = 48;
    const int fullRows = 64;
    const int fullCols = 64;
    const int cropT = 2, cropB = 18;
    const int cropL = 12, cropR = 2;
    const int rows = fullRows - cropT - cropB; // 44
    const int cols = fullCols - cropL - cropR; // 50

    ReconGeometry fullGeom;
    fullGeom.modality = ReconModality::ConeBeam;
    fullGeom.sodMm = 70.0;
    fullGeom.sddMm = 210.0;
    fullGeom.pixelWidthMm = 1.5;
    fullGeom.pixelHeightMm = 1.5;
    fullGeom.voxelWidthMm = 0.5;
    fullGeom.voxelHeightMm = 0.5;
    fullGeom.detRows = fullRows;
    fullGeom.detCols = fullCols;
    fullGeom.uCorPx = 0.5 * (fullCols - 1);   // 31.5
    fullGeom.vCenterPx = 0.5 * (fullRows - 1); // 31.5
    fullGeom.totalFrames = numViews;
    fullGeom.startAngleDeg = 0.0;
    fullGeom.angularSpanDeg = 360.0;
    fullGeom.verticalFlip = true;

    ReconRoiBox fullRoi{-12.0, 12.0, -12.0, 12.0, -12.0, 12.0};
    const int nx = fullRoi.nx(0.5), ny = fullRoi.ny(0.5), nz = fullRoi.nz(0.5);
    // Build a realistic 3D phantom with strong vertical slope (dr/dz != 0) on BOTH lower and upper halves:
    // an off-axis tilted elliptical ring spanning z in [-8, +8] mm so vertical ray mismatch visibly
    // splits edges at both zLow and zHigh (just like real industrial CBCT parts!).
    std::vector<float> vol(static_cast<std::size_t>(nx) * ny * nz, 0.0f);
    for (int iz = 0; iz < nz; ++iz) {
        const double z = fullRoi.zMinMm + (iz + 0.5) * 0.5;
        if (std::abs(z) > 8.5) continue;
        const double cx = 0.65 * z; // Strong axial tilt -> sharp dr/dz sensitivity!
        const double cy = -0.45 * z;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = fullRoi.yMinMm + (iy + 0.5) * 0.5;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = fullRoi.xMinMm + (ix + 0.5) * 0.5;
                const double r = std::hypot(x - cx, y - cy);
                if (r >= 2.0 && r <= 4.5) {
                    vol[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] = 0.08f;
                }
            }
        }
    }

    LeapReconBackend be(/*forceCpu=*/true);
    const auto fp = be.forwardProjectVolume(fullGeom, fullRoi, vol, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const double i0 = 40000.0;
    for (int v = 0; v < numViews; ++v) {
        std::vector<float> raw(static_cast<std::size_t>(rows) * cols, static_cast<float>(i0));
        for (int rawR = 0; rawR < rows; ++rawR) {
            const int fullFlippedR = fullRows - 1 - (cropT + rawR);
            const float *src = fp.projections.data() + (static_cast<std::size_t>(v) * fullRows + fullFlippedR) * fullCols;
            float *dst = raw.data() + static_cast<std::size_t>(rawR) * cols;
            for (int c = 0; c < cols; ++c) {
                dst[c] = static_cast<float>(i0 * std::exp(-static_cast<double>(src[cropL + c])));
            }
        }
        QFile f(tmp.filePath(QStringLiteral("proj_%1.raw").arg(v, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(raw.size() * sizeof(float))),
                  static_cast<qint64>(raw.size() * sizeof(float)));
        f.close();
    }

    const ReconDatasetInfo info = scanReconDataset(tmp.path(), /*forceRawBinary=*/true);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();

    // User supplies ONLY geometry + naive center (24.5, 21.5) with ZERO knowledge of cropL/cropR/cropT/cropB!
    ReconGeometry g = fullGeom;
    g.detRows = rows;
    g.detCols = cols;
    g.uCorPx = 0.5 * (cols - 1);    // naive 24.5 (true = 31.5 - 12 = 19.5)
    g.vCenterPx = 0.5 * (rows - 1); // naive 21.5 (true = 43 - (31.5 - 2) = 13.5)
    g.rawHeaderBytes = 0;
    g.rawPixelType = RawProjectionPixelType::Float32;
    g.forceRawBinary = true;
    g.darkFlat.airMode = AirFieldMode::FixedScalar;
    g.darkFlat.airFixedValue = i0;

    DarkFlatCache df;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(info, g, &df, &err)) << err.toStdString();

    // 1. Auto-calibrate vCenterPx from headerless cropped RAW!
    VCenterSearchOptions vOpts;
    vOpts.fullResolutionFinePass = true;
    const VCenterSearchResult vRes = calibrateVerticalCenter(
        be, info, g, fullRoi, df.darkPixels, df.airPixels, vOpts, HardwareProfile::CpuOnly);
    ASSERT_TRUE(vRes.ok) << vRes.errorText.toStdString();
    EXPECT_TRUE(vRes.applied);
    EXPECT_NEAR(vRes.bestVCenterPx, 13.5, 2.0);
    EXPECT_NEAR(vRes.coarseUCorUsedPx, 19.5, 1.5);

    // 2. Chain into wide horizontal COR calibration using calibrated vCenterPx!
    const double dz = vCenterDeltaZMm(g, g.vCenterPx, vRes.bestVCenterPx);
    g.vCenterPx = vRes.bestVCenterPx;
    CorSearchOptions cOpts;
    cOpts.zMm = 5.0 + dz;
    cOpts.useProjectionCoarseInit = true;
    cOpts.manualCenterPx = vRes.coarseUCorUsedPx;
    cOpts.coarseHalfRangePx = 4.0;
    cOpts.coarseStepPx = 1.0;
    cOpts.fineHalfRangePx = 1.5;
    cOpts.fineStepPx = 0.25;
    cOpts.previewBinFactor = 1;
    const CorSearchResult cRes = be.calibrateCor(
        info, g, fullRoi, df.darkPixels, df.airPixels, cOpts, HardwareProfile::CpuOnly);
    ASSERT_TRUE(cRes.ok) << cRes.errorText.toStdString();
    EXPECT_NEAR(cRes.bestCorPx, 19.5, 0.75);
}

TEST(CtReconTest, HelicalKatsevichHonorsAsymmetricVCenterAndAllFormats) {
    // 1. Verify geometry.json (vCenterPx, cropTop/cropBottom/fullHeight, principalPointPx),
    //    header.ini (fCenterY), and Phoenix .pca (cy with verticalFlip=true) all parse exact vCenterPx!
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const int rows = 20, cols = 24;
    auto writeRawFrames = [&](const QString &dir) {
        ASSERT_TRUE(QDir().mkpath(dir));
        std::vector<float> buf(static_cast<std::size_t>(rows) * cols, 10000.0f);
        for (int i = 0; i < 4; ++i) {
            QFile f(QDir(dir).filePath(QStringLiteral("proj_%1.raw").arg(i, 4, 10, QLatin1Char('0'))));
            ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(f.write(reinterpret_cast<const char *>(buf.data()), static_cast<qint64>(buf.size() * 4)),
                      static_cast<qint64>(buf.size() * 4));
            f.close();
        }
    };

    // Case 1A: geometry.json with cropTop=2, cropBottom=10, fullHeight=32 -> flipped vCenterPx = 19 - (15.5 - 2) = 5.5
    {
        const QString d = tmp.filePath(QStringLiteral("json_crop"));
        writeRawFrames(d);
        QFile jf(QDir(d).filePath(QStringLiteral("geometry.json")));
        ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        jf.write("{\"sodMm\":120,\"sddMm\":240,\"pixelSizeMm\":0.2,\"cropTop\":2,\"cropBottom\":10,\"fullHeight\":32}");
        jf.close();
        // Also write a tiny 20x24 rvct so detRows/detCols are auto-detected without manual override
        QFile rf(QDir(d).filePath(QStringLiteral("proj_0000.rvct")));
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        QByteArray hdr(256, '\0');
        qToLittleEndian<quint32>(cols, reinterpret_cast<uchar *>(hdr.data() + 22 * 4));
        qToLittleEndian<quint32>(rows, reinterpret_cast<uchar *>(hdr.data() + 23 * 4));
        rf.write(hdr);
        std::vector<float> buf(static_cast<std::size_t>(rows) * cols, 10000.0f);
        rf.write(reinterpret_cast<const char *>(buf.data()), static_cast<qint64>(buf.size() * 4));
        rf.close();
        const ReconDatasetInfo info = scanReconDataset(d);
        ASSERT_TRUE(info.valid) << info.errorText.toStdString();
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 5.5, 1e-4);
    }

    // Case 1B: Phoenix .pca with cy=6.0 on 20-row detector -> verticalFlip=true => vCenterPx = 19 - 6 = 13.0
    {
        const QString d = tmp.filePath(QStringLiteral("pca_flip"));
        writeRawFrames(d);
        QFile pf(QDir(d).filePath(QStringLiteral("scan.pca")));
        ASSERT_TRUE(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
        pf.write("[Geometry]\nFOD=100\nFDD=200\ncx=11.5\ncy=6.0\nTilt=30\n"
                 "[Image]\nDimX=24\nDimY=20\n[Detector]\nPixelsizeX=0.2\nPixelsizeY=0.2\n");
        pf.close();
        const ReconDatasetInfo info = scanReconDataset(d, /*forceRawBinary=*/true);
        ASSERT_TRUE(info.valid) << info.errorText.toStdString();
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 13.0, 1e-4);
    }

    // 2. Verify Helical Katsevich tables & job signature honor asymmetric vCenterPx!
    ct::helical::HelicalGeometryParams hp1;
    hp1.detRows = 64;
    hp1.detCols = 64;
    hp1.uCorPx = 31.5;
    hp1.vCenterPx = 31.5;
    hp1.sodMm = 120.0;
    hp1.sddMm = 240.0;
    hp1.pixelSizeMm = 0.5;
    hp1.voxelSizeMm = 0.25;
    hp1.pitchMmPerTurn = 16.0;
    hp1.projsPerTurn = 64;
    hp1.totalFrames = 128;
    hp1.rebinRows = 64;

    ct::helical::HelicalGeometryParams hp2 = hp1;
    hp2.vCenterPx = 21.5; // 10 px asymmetric vertical shift

    ct::helical::HelicalRoiBox hroi{-8.0, 8.0, -8.0, 8.0, -4.0, 4.0};
    const auto t1 = ct::helical::buildKatsevichTables(hp1, hroi);
    const auto t2 = ct::helical::buildKatsevichTables(hp2, hroi);
    bool tablesDiffer = false;
    for (std::size_t i = 0; i < t1.fwdIdx.size(); ++i) {
        if (t1.fwdIdx[i] != t2.fwdIdx[i]) {
            tablesDiffer = true;
            break;
        }
    }
    EXPECT_TRUE(tablesDiffer);

    ct::helical::DatasetScanInfo hinfo;
    hinfo.valid = true;
    hinfo.directory = tmp.path();
    std::vector<float> air(static_cast<std::size_t>(hp1.detRows) * hp1.detCols, 10000.0f);
    ct::helical::HelicalExportOptions eo;
    const QString sig1 = ct::helical::computeReconJobSignature(hinfo, hp1, hroi, air, eo);
    const QString sig2 = ct::helical::computeReconJobSignature(hinfo, hp2, hroi, air, eo);
    EXPECT_NE(sig1, sig2);
}

TEST(CtReconTest, RealCbctDatasetEndToEndOptionalEnv) {
    const QString dir = qEnvironmentVariable("CT_CBCT_REAL_DIR").trimmed();
    if (dir.isEmpty() || !QDir(dir).exists()) {
        GTEST_SKIP() << "Set CT_CBCT_REAL_DIR to run the real CBCT dataset end-to-end test";
    }
    const auto info = scanReconDataset(dir);
    ASSERT_TRUE(info.valid) << info.errorText.toStdString();
    EXPECT_EQ(info.inferredModality, ReconModality::ConeBeam);
    EXPECT_GT(info.framePaths.size(), 64);

    auto geom = info.detectedGeometry;
    DarkFlatCache dfCache;
    QString err;
    ASSERT_TRUE(ensureDarkFlatFields(info, geom, &dfCache, &err)) << err.toStdString();

    auto be = createReconBackend(ReconModality::ConeBeam, ReconBackendKind::Auto);
    const auto scouts = be->buildOrthogonalScouts(info, geom, dfCache.darkPixels, dfCache.airPixels);
    ASSERT_TRUE(scouts.ok) << scouts.errorText.toStdString();
    EXPECT_GT(scouts.width, 64);
    EXPECT_GT(scouts.height, 64);

    // Reconstruct central slice at 4x coarse voxel for fast end-to-end smoke check
    auto coarseGeom = geom;
    coarseGeom.voxelWidthMm = geom.voxelWidthMm * 4.0;
    coarseGeom.voxelHeightMm = geom.voxelHeightMm * 4.0;
    const auto sl = be->reconstructSingleSlice(
        info, coarseGeom, info.suggestedRoi, dfCache.darkPixels, dfCache.airPixels,
        0.0, HardwareProfile::AutoMaximize);
    ASSERT_TRUE(sl.ok) << sl.errorText.toStdString();
    EXPECT_GT(sl.width, 32);
    EXPECT_GT(sl.height, 32);
    EXPECT_GT(sl.maxVal, sl.minVal);
}

TEST(CtReconTest, BatchQueueManualRoiImmutableAcrossRepeatedRunsCancelAndFailureRetry) {
    // Reproduces PR #21 review item 1: 48-frame 50x44 tilted-ring RAW, customGeometry vCenterPx=21.5,
    // autoCor=true, autoRoi=false, manualRoi Z=[-5,-2]. Repeated runs feeding summary.items back
    // (plus cancel-after-calibration retry & failure retry) MUST keep manualRoi immutable and
    // produce identical usedRoi, calibratedVCenterPx, calibratedCorPx, and output slices.
    QTemporaryDir dataDir;
    ASSERT_TRUE(dataDir.isValid());
    const int nViews = 48;
    const int detCols = 50;
    const int detRows = 44;

    ReconGeometry trueGeom;
    trueGeom.modality = ReconModality::ConeBeam;
    trueGeom.sodMm = 60.0;
    trueGeom.sddMm = 180.0;
    trueGeom.pixelWidthMm = 1.0;
    trueGeom.pixelHeightMm = 1.0;
    trueGeom.voxelWidthMm = 1.0 / 3.0;
    trueGeom.voxelHeightMm = 1.0 / 3.0;
    trueGeom.detCols = detCols;
    trueGeom.detRows = detRows;
    trueGeom.totalFrames = nViews;
    trueGeom.projsPerTurn = nViews;
    trueGeom.uCorPx = 24.5;
    trueGeom.vCenterPx = 12.0; // Deliberately shifted from naive 21.5 so vCenter calibration applies non-zero dz!
    trueGeom.angularSpanDeg = 360.0;
    trueGeom.verticalFlip = true;

    const ReconRoiBox phantomRoi{-9.0, 9.0, -9.0, 9.0, -4.0, 10.5};
    const int pnx = phantomRoi.nx(trueGeom.voxelWidthMm);
    const int pny = phantomRoi.ny(trueGeom.voxelWidthMm);
    const int pnz = phantomRoi.nz(trueGeom.voxelHeightMm);
    std::vector<float> phantom(static_cast<std::size_t>(pnz) * pny * pnx, 0.0f);
    for (int iz = 0; iz < pnz; ++iz) {
        const double z = phantomRoi.zMinMm + (static_cast<double>(iz) + 0.5) * trueGeom.voxelHeightMm;
        const double ringR = 5.2 + 0.16 * z;
        for (int iy = 0; iy < pny; ++iy) {
            const double y = phantomRoi.yMinMm + (static_cast<double>(iy) + 0.5) * trueGeom.voxelWidthMm;
            for (int ix = 0; ix < pnx; ++ix) {
                const double x = phantomRoi.xMinMm + (static_cast<double>(ix) + 0.5) * trueGeom.voxelWidthMm;
                const double r = std::hypot(x - 0.8, y + 0.5);
                if (std::abs(r - ringR) <= 1.2 && z >= -3.5 && z <= 9.5) {
                    phantom[(static_cast<std::size_t>(iz) * pny + iy) * pnx + ix] = 0.045f;
                }
            }
        }
    }

    LeapReconBackend leap(/*forceCpu=*/true);
    const ForwardProjectResult fp = leap.forwardProjectVolume(trueGeom, phantomRoi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    const std::size_t frameN = static_cast<std::size_t>(detRows) * detCols;
    for (int v = 0; v < nViews; ++v) {
        std::vector<std::uint16_t> rawU16(frameN, 0);
        for (int r = 0; r < detRows; ++r) {
            const int srcR = detRows - 1 - r; // verticalFlip = true
            for (int c = 0; c < detCols; ++c) {
                const float att = fp.projections[static_cast<std::size_t>(v) * frameN + static_cast<std::size_t>(srcR) * detCols + c];
                const double val = std::clamp(40000.0 * std::exp(-static_cast<double>(att)), 1.0, 65535.0);
                rawU16[static_cast<std::size_t>(r) * detCols + c] = static_cast<std::uint16_t>(std::lround(val));
            }
        }
        QFile f(QDir(dataDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(v, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(rawU16.data()),
                          static_cast<qint64>(rawU16.size() * sizeof(std::uint16_t))),
                  static_cast<qint64>(rawU16.size() * sizeof(std::uint16_t)));
    }

    ReconGeometry customGeom = trueGeom;
    customGeom.uCorPx = 24.5;
    customGeom.vCenterPx = 21.5; // Naive midpoint prior
    customGeom.forceRawBinary = true;
    customGeom.rawHeaderBytes = 0;
    customGeom.rawPixelType = RawProjectionPixelType::UInt16;
    customGeom.rawBigEndian = false;
    customGeom.darkFlat.airMode = AirFieldMode::FixedScalar;
    customGeom.darkFlat.airFixedValue = 40000.0;
    customGeom.darkFlat.perViewAirDriftNorm = false;

    const ReconRoiBox origManualRoi{-9.0, 9.0, -9.0, 9.0, -5.0, -2.0};
    BatchQueueItem baseItem;
    baseItem.inputDir = dataDir.path();
    baseItem.displayName = QStringLiteral("tilted_ring_raw");
    baseItem.enabled = true;
    baseItem.useCustomGeometry = true;
    baseItem.customGeometry = customGeom;
    baseItem.autoCor = true;
    baseItem.autoRoi = false;
    baseItem.manualRoi = origManualRoi;

    BatchQueueOptions bOpts;
    bOpts.hardwareProfile = HardwareProfile::CpuOnly;
    bOpts.preferredBackend = ReconBackendKind::LeapCpu;
    bOpts.exportTemplate.bitDepth = OutputBitDepth::Float32;
    bOpts.exportTemplate.skipExistingSlabs = false;
    bOpts.useHighestAccuracyCor = false;

    std::vector<BatchQueueItem> curItems = {baseItem};
    ReconRoiBox refUsedRoi;
    double refCorPx = 0.0;
    double refVCenterPx = 0.0;
    QByteArray refSlice0Bytes;

    for (int run = 0; run < 3; ++run) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        curItems[0].state = BatchQueueItemState::Pending;
        curItems[0].outputDir = outDir.path();
        bOpts.unifiedOutputRoot = outDir.path();

        const BatchQueueSummary sum = runReconBatchQueue(curItems, bOpts);
        ASSERT_EQ(sum.completedItems, 1) << sum.items[0].errorText.toStdString();
        const BatchQueueItem &res = sum.items[0];
        EXPECT_NEAR(res.manualRoi.zMinMm, origManualRoi.zMinMm, 1e-9);
        EXPECT_NEAR(res.manualRoi.zMaxMm, origManualRoi.zMaxMm, 1e-9);
        EXPECT_NEAR(res.customGeometry.vCenterPx, 21.5, 1e-9);
        EXPECT_GT(res.vCenterSearchCalls, 0);
        EXPECT_GT(res.corSearchCalls, 0);
        // vCenter calibration must have actually shifted working Z away from origManualRoi!
        EXPECT_GT(std::abs(res.usedRoi.zMinMm - origManualRoi.zMinMm), 0.5);

        QFile s0(QDir(outDir.path()).filePath(QStringLiteral("slice_00000.tiff")));
        ASSERT_TRUE(s0.open(QIODevice::ReadOnly));
        const QByteArray bytes = s0.readAll();
        ASSERT_FALSE(bytes.isEmpty());

        if (run == 0) {
            refUsedRoi = res.usedRoi;
            refCorPx = res.calibratedCorPx;
            refVCenterPx = res.calibratedVCenterPx;
            refSlice0Bytes = bytes;
        } else {
            EXPECT_NEAR(res.usedRoi.zMinMm, refUsedRoi.zMinMm, 1e-6);
            EXPECT_NEAR(res.usedRoi.zMaxMm, refUsedRoi.zMaxMm, 1e-6);
            EXPECT_NEAR(res.calibratedCorPx, refCorPx, 1e-6);
            EXPECT_NEAR(res.calibratedVCenterPx, refVCenterPx, 1e-6);
            EXPECT_EQ(bytes, refSlice0Bytes);
        }
        // Feed summary.items directly into the next run (exact UI writeback pattern!)
        curItems = sum.items;
    }

    // Cancel immediately after calibration (entering Reconstructing) then retry -> still identical!
    {
        QTemporaryDir cancelOut, retryOut;
        ASSERT_TRUE(cancelOut.isValid() && retryOut.isValid());
        curItems[0].state = BatchQueueItemState::Pending;
        curItems[0].outputDir = cancelOut.path();
        std::atomic<bool> cancelFlag{false};
        const BatchQueueSummary canceledSum = runReconBatchQueue(
            curItems, bOpts, &cancelFlag,
            [&](int, const BatchQueueItem &it) {
                if (it.state == BatchQueueItemState::Reconstructing) cancelFlag.store(true);
            });
        ASSERT_TRUE(canceledSum.canceled);
        EXPECT_NEAR(canceledSum.items[0].manualRoi.zMinMm, origManualRoi.zMinMm, 1e-9);
        EXPECT_NEAR(canceledSum.items[0].manualRoi.zMaxMm, origManualRoi.zMaxMm, 1e-9);

        auto retryItems = canceledSum.items;
        retryItems[0].outputDir = retryOut.path();
        bOpts.retryFailedOnly = true;
        const BatchQueueSummary retrySum = runReconBatchQueue(retryItems, bOpts);
        ASSERT_EQ(retrySum.completedItems, 1) << retrySum.items[0].errorText.toStdString();
        EXPECT_NEAR(retrySum.items[0].manualRoi.zMinMm, origManualRoi.zMinMm, 1e-9);
        EXPECT_NEAR(retrySum.items[0].usedRoi.zMinMm, refUsedRoi.zMinMm, 1e-6);
        EXPECT_NEAR(retrySum.items[0].calibratedCorPx, refCorPx, 1e-6);
    }

    // Failure retry (invalid manual ROI -> fail -> restore -> retry) -> identical!
    {
        QTemporaryDir failOut, retryOut;
        ASSERT_TRUE(failOut.isValid() && retryOut.isValid());
        auto failItems = curItems;
        failItems[0].state = BatchQueueItemState::Pending;
        failItems[0].outputDir = failOut.path();
        failItems[0].manualRoi.xMinMm = 1.0;
        failItems[0].manualRoi.xMaxMm = 1.0; // invalid zero width
        bOpts.retryFailedOnly = false;
        const BatchQueueSummary failSum = runReconBatchQueue(failItems, bOpts);
        ASSERT_EQ(failSum.failedItems, 1);

        auto fixItems = failSum.items;
        fixItems[0].manualRoi = origManualRoi;
        fixItems[0].outputDir = retryOut.path();
        bOpts.retryFailedOnly = true;
        const BatchQueueSummary retrySum = runReconBatchQueue(fixItems, bOpts);
        ASSERT_EQ(retrySum.completedItems, 1);
        EXPECT_NEAR(retrySum.items[0].manualRoi.zMinMm, origManualRoi.zMinMm, 1e-9);
        EXPECT_NEAR(retrySum.items[0].usedRoi.zMinMm, refUsedRoi.zMinMm, 1e-6);
        EXPECT_NEAR(retrySum.items[0].calibratedCorPx, refCorPx, 1e-6);
    }
}

TEST(CtReconTest, ZeroBasedVerticalCenterParsingStrictAndFlipAware) {
    // Reproduces PR #21 review item 2: 4 x 24x20 UInt16 TIFF frames (detCols=24, detRows=20).
    // Verifies 0 (first row), 0.125 (sub-pixel), 19 (last row), non-numeric, out-of-bounds, and flip.
    auto makeTiffDir = [](QTemporaryDir &dir) {
        ASSERT_TRUE(dir.isValid());
        const int w = 24, h = 20;
        std::vector<float> pix(static_cast<std::size_t>(w) * h, 0.25f);
        for (int i = 0; i < 4; ++i) {
            const QString p = QDir(dir.path()).filePath(QStringLiteral("proj_%1.tiff").arg(i, 4, 10, QLatin1Char('0')));
            ASSERT_TRUE(ct::helical::saveSliceTiffUInt16(p, pix.data(), w, h, 0.1, 0.0f, 1.0f));
        }
    };

    // 1) geometry.json: vCenterPx = 0, 0.125, 19, principalPointPx=[11.5, 19], invalid types, out-of-bounds
    {
        QTemporaryDir d;
        makeTiffDir(d);
        auto writeGeomAndScan = [&](const QByteArray &json) {
            QFile f(QDir(d.path()).filePath(QStringLiteral("geometry.json")));
            EXPECT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(json);
            f.close();
            return scanReconDataset(d.path());
        };

        auto info = writeGeomAndScan(R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":0})");
        ASSERT_TRUE(info.valid);
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 0.0, 1e-6);

        // Also check ct::helical::scanProjectionDataset directly for vCenterPx = 0!
        const auto hInfo0 = ct::helical::scanProjectionDataset(d.path());
        ASSERT_TRUE(hInfo0.valid);
        EXPECT_NEAR(hInfo0.detectedParams.vCenterPx, 0.0, 1e-6);

        info = writeGeomAndScan(R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":0.125})");
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 0.125, 1e-6);

        info = writeGeomAndScan(R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":19})");
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 19.0, 1e-6);

        // principalPointPx=[11.5, 19] with default verticalFlip=true -> flipped vCenterPx = 19 - 19 = 0.0
        info = writeGeomAndScan(R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"principalPointPx":[11.5, 19]})");
        EXPECT_NEAR(info.detectedGeometry.uCorPx, 11.5, 1e-6);
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 0.0, 1e-6);

        // principalPointPx=[0, 0] with default verticalFlip=true -> u=0.0, flipped vCenterPx = 19.0
        info = writeGeomAndScan(R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"principalPointPx":[0, 0]})");
        EXPECT_NEAR(info.detectedGeometry.uCorPx, 0.0, 1e-6);
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 19.0, 1e-6);

        // Non-numeric strings/booleans/null MUST NOT coerce to 0.0; must keep midpoint 9.5
        for (const char *bad : {
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":"abc"})",
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":"0"})",
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":true})",
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":null})",
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":-0.1})",
                 R"({"sodMm":100,"sddMm":200,"pixelWidthMm":0.1,"vCenterPx":20})"}) {
            info = writeGeomAndScan(bad);
            EXPECT_NEAR(info.detectedGeometry.vCenterPx, 9.5, 1e-6) << "Failed for: " << bad;
            const auto hBad = ct::helical::scanProjectionDataset(d.path());
            EXPECT_NEAR(hBad.detectedParams.effectiveVCenterPx(), 9.5, 1e-6) << "Helical failed for: " << bad;
        }
    }

    // 2) header.ini: fCenterY = 0, 6, 0.125, 19, invalid, out-of-bounds
    {
        QTemporaryDir d;
        makeTiffDir(d);
        auto writeIniAndScan = [&](const QByteArray &ini) {
            QFile f(QDir(d.path()).filePath(QStringLiteral("header.ini")));
            EXPECT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
            f.write(ini);
            f.close();
            return scanReconDataset(d.path());
        };

        auto info = writeIniAndScan("[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=0\n");
        ASSERT_TRUE(info.valid);
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 19.0, 1e-6); // 20-1 - 0 = 19

        info = writeIniAndScan("[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=6\n");
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 13.0, 1e-6); // 20-1 - 6 = 13

        info = writeIniAndScan("[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=0.125\n");
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 18.875, 1e-6);

        info = writeIniAndScan("[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=19\n");
        EXPECT_NEAR(info.detectedGeometry.vCenterPx, 0.0, 1e-6);

        for (const char *bad : {
                 "[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=abc\n",
                 "[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=\n",
                 "[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=-1\n",
                 "[Reconstruction]\nfFOD=100\nfFDD=200\nfPixelSize=0.1\nfCenterY=20\n"}) {
            info = writeIniAndScan(bad);
            EXPECT_NEAR(info.detectedGeometry.vCenterPx, 9.5, 1e-6) << "Failed for INI: " << bad;
        }
    }
}

TEST(CtReconTest, BatchQueueAcquisitionGeometryDirectZeroSearchAndFailClosed) {
    // Verifies batch queue AcquisitionGeometryDirect on geometry.json with raw size + asymmetric ROI:
    // zero vCenter/COR search calls, exact mapped (u,v), and fail-closed on headerless or conflicting ROI.
    QTemporaryDir goodDir, badDir, outGood, outBad;
    ASSERT_TRUE(goodDir.isValid() && badDir.isValid() && outGood.isValid() && outBad.isValid());

    const int detCols = 40, detRows = 32, nViews = 24;
    std::vector<float> pix(static_cast<std::size_t>(detCols) * detRows, 0.2f);
    for (int i = 0; i < nViews; ++i) {
        const QString p1 = QDir(goodDir.path()).filePath(QStringLiteral("p_%1.tiff").arg(i, 4, 10, QLatin1Char('0')));
        const QString p2 = QDir(badDir.path()).filePath(QStringLiteral("p_%1.tiff").arg(i, 4, 10, QLatin1Char('0')));
        ASSERT_TRUE(ct::helical::saveSliceTiffUInt16(p1, pix.data(), detCols, detRows, 0.5, 0.0f, 1.0f));
        ASSERT_TRUE(ct::helical::saveSliceTiffUInt16(p2, pix.data(), detCols, detRows, 0.5, 0.0f, 1.0f));
    }

    // Raw 64x64, ROI=[10, 8, 40, 32], no PP -> raw mid=(31.5, 31.5), out=(21.5, 23.5), residual=+1.25 -> u=22.75
    // Because TIFF loader has verticalFlip=true, flipped v = (32 - 1) - 23.5 = 7.5
    {
        QFile f(QDir(goodDir.path()).filePath(QStringLiteral("geometry.json")));
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(R"({
            "sodMm": 150.0,
            "sddMm": 300.0,
            "pixelWidthMm": 0.5,
            "pixelHeightMm": 0.5,
            "detector": {
                "rawWidth": 64,
                "rawHeight": 64,
                "binX": 1,
                "binY": 1,
                "clockwiseDegrees": 0,
                "flipX": false,
                "flipY": false,
                "roi": [10, 8, 40, 32],
                "corResidualPx": 1.25
            }
        })");
    }

    BatchQueueItem goodItem;
    goodItem.inputDir = goodDir.path();
    goodItem.outputDir = outGood.path();
    goodItem.enabled = true;
    goodItem.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
    goodItem.autoCor = true; // Must be bypassed by AcquisitionGeometryDirect!
    goodItem.autoRoi = false;
    goodItem.manualRoi = {-4.0, 4.0, -4.0, 4.0, -1.0, 1.0};

    BatchQueueItem badItem = goodItem;
    badItem.inputDir = badDir.path(); // Headerless TIFF without acquisition geometry!
    badItem.outputDir = outBad.path();

    BatchQueueOptions opts;
    opts.hardwareProfile = HardwareProfile::CpuOnly;
    opts.preferredBackend = ReconBackendKind::LeapCpu;
    opts.exportTemplate.bitDepth = OutputBitDepth::UInt16;
    opts.exportTemplate.skipExistingSlabs = false;

    const BatchQueueSummary sum = runReconBatchQueue({goodItem, badItem}, opts);
    ASSERT_EQ(sum.items.size(), 2u);
    EXPECT_EQ(sum.items[0].state, BatchQueueItemState::Completed) << sum.items[0].errorText.toStdString();
    EXPECT_EQ(sum.items[0].vCenterSearchCalls, 0);
    EXPECT_EQ(sum.items[0].corSearchCalls, 0);
    EXPECT_NEAR(sum.items[0].calibratedCorPx, 22.75, 1e-6);
    EXPECT_NEAR(sum.items[0].calibratedVCenterPx, 7.5, 1e-6);
    EXPECT_FALSE(sum.items[0].centerSourceText.isEmpty());

    // Headerless item MUST fail closed (never silently fall back to cropped midpoint)
    EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Failed);
    EXPECT_EQ(sum.items[1].vCenterSearchCalls, 0);
    EXPECT_EQ(sum.items[1].corSearchCalls, 0);
    EXPECT_FALSE(sum.items[1].errorText.isEmpty());
}

} // namespace

int main(int argc, char **argv) {
    QCoreApplication app(argc, argv);
    ::testing::InitGoogleTest(&argc, argv);
    return RUN_ALL_TESTS();
}
