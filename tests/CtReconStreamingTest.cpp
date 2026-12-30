#include "io/CtImageCodec.h"
#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconBatchQueue.h"
#include "processing/recon/ReconDatasetIO.h"
#include "processing/recon/ReconProjectionSource.h"
#include "processing/recon/ReconSessionCheckpoint.h"
#include "processing/recon/ReconNonV1PublishInternal.h"
#include "processing/recon/ReconPhase2Helpers.h"
#include "processing/recon/ReconRouter.h"
#include "processing/recon/ReconSessionExportBridge.h"
#include "processing/recon/ReconSessionPreview.h"
#include "processing/recon/ReconSessionTypes.h"
#include "processing/helical/HelicalDatasetIO.h"
#include "processing/helical/HelicalEngine.h"
#include "processing/helical/HelicalProjectionCache.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QLockFile>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <future>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#ifdef Q_OS_WIN
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif

namespace ct::recon {
namespace {

constexpr double kPi = 3.14159265358979323846;

QString sha256Hex(const QByteArray &bytes) {
    return QString::fromLatin1(QCryptographicHash::hash(bytes, QCryptographicHash::Sha256).toHex());
}

void writeBytesChecked(const QString &path, const QByteArray &bytes) {
    QDir().mkpath(QFileInfo(path).absolutePath());
    QFile f(path);
    ASSERT_TRUE(f.open(QIODevice::WriteOnly));
    ASSERT_EQ(f.write(bytes), bytes.size());
}

struct CompareMetrics {
    double relL2 = 0.0;
    double maxAbs = 0.0;
    double peakRef = 0.0;
    double pearson = 0.0;
};

CompareMetrics compareVolumes(const std::vector<float> &a, const std::vector<float> &b) {
    CompareMetrics m;
    if (a.size() != b.size() || a.empty()) return m;
    double sumDiff2 = 0.0, sumRef2 = 0.0;
    double meanA = 0.0, meanB = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        meanA += a[i];
        meanB += b[i];
        m.peakRef = std::max(m.peakRef, static_cast<double>(std::abs(b[i])));
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        sumDiff2 += d * d;
        sumRef2 += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        m.maxAbs = std::max(m.maxAbs, std::abs(d));
    }
    meanA /= static_cast<double>(a.size());
    meanB /= static_cast<double>(b.size());
    double cov = 0.0, varA = 0.0, varB = 0.0;
    for (std::size_t i = 0; i < a.size(); ++i) {
        const double da = a[i] - meanA;
        const double db = b[i] - meanB;
        cov += da * db;
        varA += da * da;
        varB += db * db;
    }
    m.relL2 = (sumRef2 > 1e-12) ? std::sqrt(sumDiff2 / sumRef2) : std::sqrt(sumDiff2);
    m.pearson = (varA > 1e-12 && varB > 1e-12) ? (cov / std::sqrt(varA * varB)) : 1.0;
    return m;
}

// Builds a synthetic 3D cylinder + off-center high-density pin phantom (ZYX layout).
std::vector<float> makeCylinderPinPhantom(int nx, int ny, int nz,
                                          double xMin, double yMin, double zMin,
                                          double voxW, double voxH,
                                          double cylRadiusMm = 18.0,
                                          double pinX = 7.0, double pinY = -5.0) {
    std::vector<float> vol(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    for (int iz = 0; iz < nz; ++iz) {
        const double z = zMin + (iz + 0.5) * voxH;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = yMin + (iy + 0.5) * voxW;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = xMin + (ix + 0.5) * voxW;
                float val = 0.0f;
                const double r = std::hypot(x, y);
                if (r <= cylRadiusMm && std::abs(z) <= 18.0) {
                    val = 0.020f;
                }
                if (std::hypot(x - pinX, y - pinY) <= 3.5 && std::abs(z) <= 14.0) {
                    val = 0.055f;
                }
                vol[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] = val;
            }
        }
    }
    return vol;
}

struct SessionWriterHelper {
    QString runDir;
    QString runId;
    QString sessionSha256;
    std::vector<CommittedProjectionRecord> committed;

    void writeSessionJson(const QJsonObject &obj) {
        runId = obj.value(QStringLiteral("runId")).toString();
        const QByteArray bytes = QJsonDocument(obj).toJson(QJsonDocument::Indented);
        sessionSha256 = sha256Hex(bytes);
        writeBytesChecked(QDir(runDir).filePath(QStringLiteral("scan_session.json")), bytes);
    }

    CommittedProjectionRecord appendProjectionFloat32Raw(int idx1Based,
                                                         const std::vector<float> &attPixels,
                                                         int width,
                                                         int height,
                                                         double angleDeg,
                                                         double szMm,
                                                         double dzMm,
                                                         double txMm,
                                                         PoseSource poseSource = PoseSource::Measured,
                                                         bool poseTrusted = true,
                                                         const QString &aggVer = QStringLiteral("single-f32-v1"),
                                                         bool omitTrailingNewline = false,
                                                         const QString &timeSource = QString()) {
        const QString rel = QStringLiteral("Projections/Proj_%1.raw").arg(idx1Based, 6, 10, QLatin1Char('0'));
        QByteArray bytes(reinterpret_cast<const char *>(attPixels.data()),
                         static_cast<int>(attPixels.size() * sizeof(float)));
        writeBytesChecked(QDir(runDir).filePath(rel), bytes);

        CommittedProjectionRecord r;
        r.schemaVersion = 1;
        r.runId = runId;
        r.projectionIndex = idx1Based;
        r.sourceFrameFirst = idx1Based;
        r.sourceFrameLast = idx1Based;
        r.averagedFrames = 1;
        r.aggregationVersion = aggVer;
        r.relativePath = rel;
        r.pixelFormat = QStringLiteral("Float32");
        r.storageContainer = QStringLiteral("raw");
        r.width = width;
        r.height = height;
        r.byteLength = bytes.size();
        r.sha256 = sha256Hex(bytes);
        r.appliedCorrections = {true, true, true};
        r.cumulativeAngleDeg = angleDeg;
        r.szMm = szMm;
        r.dzMm = dzMm;
        r.txMm = txMm;
        r.poseSource = poseSource;
        r.poseTrusted = poseTrusted;
        r.timeSource = timeSource;

        appendRawRecordLine(r, omitTrailingNewline);
        return r;
    }

    void appendRawRecordLine(const CommittedProjectionRecord &r, bool omitTrailingNewline = false) {
        QJsonObject obj;
        obj.insert(QStringLiteral("schemaVersion"), r.schemaVersion);
        obj.insert(QStringLiteral("runId"), r.runId);
        obj.insert(QStringLiteral("projectionIndex"), r.projectionIndex);
        obj.insert(QStringLiteral("sourceFrameRange"), QJsonArray{r.sourceFrameFirst, r.sourceFrameLast});
        obj.insert(QStringLiteral("averagedFrames"), r.averagedFrames);
        obj.insert(QStringLiteral("aggregationVersion"), r.aggregationVersion);
        obj.insert(QStringLiteral("relativePath"), r.relativePath);
        obj.insert(QStringLiteral("pixelFormat"), r.pixelFormat);
        obj.insert(QStringLiteral("storageContainer"), r.storageContainer);
        obj.insert(QStringLiteral("width"), r.width);
        obj.insert(QStringLiteral("height"), r.height);
        obj.insert(QStringLiteral("byteLength"), r.byteLength);
        obj.insert(QStringLiteral("sha256"), r.sha256);
        QJsonObject ac;
        ac.insert(QStringLiteral("offsetApplied"), r.appliedCorrections.offsetApplied);
        ac.insert(QStringLiteral("gainApplied"), r.appliedCorrections.gainApplied);
        ac.insert(QStringLiteral("defectMapApplied"), r.appliedCorrections.defectMapApplied);
        obj.insert(QStringLiteral("appliedCorrections"), ac);
        obj.insert(QStringLiteral("cumulativeAngleDeg"), r.cumulativeAngleDeg);
        obj.insert(QStringLiteral("szMm"), r.szMm);
        obj.insert(QStringLiteral("dzMm"), r.dzMm);
        obj.insert(QStringLiteral("txMm"), r.txMm);
        obj.insert(QStringLiteral("poseSource"), poseSourceToString(r.poseSource));
        obj.insert(QStringLiteral("poseTrusted"), r.poseTrusted);
        if (!r.timeSource.isEmpty()) {
            obj.insert(QStringLiteral("timeSource"), r.timeSource);
        }

        QByteArray line = QJsonDocument(obj).toJson(QJsonDocument::Compact);
        if (!omitTrailingNewline) line.append('\n');

        QFile jf(QDir(runDir).filePath(QStringLiteral("projections.committed.jsonl")));
        ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
        ASSERT_EQ(jf.write(line), line.size());

        bool exists = false;
        for (const auto &ex : committed) {
            if (ex.projectionIndex == r.projectionIndex) { exists = true; break; }
        }
        if (!exists && !omitTrailingNewline) committed.push_back(r);
    }

    void writeFinalJson(const QString &status, int plannedCount, bool publishableFlag = true, const QString &abortReason = {}) {
        QJsonObject obj;
        obj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session-final/v1"));
        obj.insert(QStringLiteral("schemaVersion"), 1);
        obj.insert(QStringLiteral("runId"), runId);
        obj.insert(QStringLiteral("status"), status);
        obj.insert(QStringLiteral("scanSessionSha256"), sessionSha256);
        obj.insert(QStringLiteral("committedLogSha256"), computeCanonicalCommittedIndexSha256(committed));
        obj.insert(QStringLiteral("plannedProjectionCount"), plannedCount);
        obj.insert(QStringLiteral("committedUniqueCount"), static_cast<int>(committed.size()));
        obj.insert(QStringLiteral("missingIndices"), QJsonArray{});
        obj.insert(QStringLiteral("untrustedPoseCount"), 0);
        obj.insert(QStringLiteral("publishable"), publishableFlag);
        obj.insert(QStringLiteral("abortReason"), abortReason);
        writeBytesChecked(QDir(runDir).filePath(QStringLiteral("session_final.json")),
                          QJsonDocument(obj).toJson(QJsonDocument::Indented));
    }
};

QJsonObject buildCbctSessionJson(const QString &runId,
                                 const ReconGeometry &geom,
                                 int plannedCount,
                                 int projsPerTurn,
                                 double spanDeg,
                                 bool flipX = false,
                                 int roiX = 0,
                                 int roiY = 0,
                                 double corResidualPx = 0.0,
                                 const QString &geomVer = QStringLiteral("test-geom-v1"),
                                 double txDriftTolMm = 0.0) {
    DetectorModeDescriptor det;
    det.rawWidth = geom.detCols + 2 * roiX;
    det.rawHeight = geom.detRows + 2 * roiY;
    det.roiX = roiX;
    det.roiY = roiY;
    det.roiW = geom.detCols;
    det.roiH = geom.detRows;
    det.flipX = flipX;
    det.flipY = false;
    det.clockwiseDegrees = 0;

    const double uOutTarget = geom.uCorPx - corResidualPx;
    const double vOutTarget = geom.vCenterPx;
    // Invert mapRawToOutput for turns=0, flipY=false
    const double rotW = static_cast<double>(det.rawWidth - 1);
    const double uRaw = flipX ? (rotW - (uOutTarget + roiX)) : (uOutTarget + roiX);
    const double vRaw = vOutTarget + roiY;

    QJsonObject txObj;
    txObj.insert(QStringLiteral("txCenterMm"), geom.txOffset.txCenterMm);
    txObj.insert(QStringLiteral("txActualMm"), geom.txOffset.txActualMm);
    txObj.insert(QStringLiteral("txMechanicalOffsetMm"), geom.txOffset.mechanicalOffsetMm());
    txObj.insert(QStringLiteral("txSignToDetectorU"), geom.txOffset.txSignToDetectorU);
    txObj.insert(QStringLiteral("txSignAppliedInOutputCoords"), geom.txOffset.txSignAppliedInOutputCoords);
    txObj.insert(QStringLiteral("txPoseSource"), QStringLiteral("Measured"));
    txObj.insert(QStringLiteral("txPoseTrusted"), true);

    QJsonObject detObj;
    detObj.insert(QStringLiteral("model"), QStringLiteral("Varex4343HE"));
    detObj.insert(QStringLiteral("modeId"), QStringLiteral("Mode2_Sim"));
    detObj.insert(QStringLiteral("binX"), 2);
    detObj.insert(QStringLiteral("binY"), 2);
    detObj.insert(QStringLiteral("rawWidth"), det.rawWidth);
    detObj.insert(QStringLiteral("rawHeight"), det.rawHeight);
    detObj.insert(QStringLiteral("pixelWidthMm"), geom.pixelWidthMm);
    detObj.insert(QStringLiteral("pixelHeightMm"), geom.pixelHeightMm);
    detObj.insert(QStringLiteral("configuredFrameRateHz"), 15.0);
    detObj.insert(QStringLiteral("clockwiseDegrees"), 0);
    detObj.insert(QStringLiteral("flipX"), flipX);
    detObj.insert(QStringLiteral("flipY"), false);
    detObj.insert(QStringLiteral("roi"), QJsonArray{roiX, roiY, geom.detCols, geom.detRows});
    detObj.insert(QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{uRaw, vRaw});
    detObj.insert(QStringLiteral("principalPointOutputPx"), QJsonArray{uOutTarget, vOutTarget});
    detObj.insert(QStringLiteral("corResidualPx"), corResidualPx);
    detObj.insert(QStringLiteral("detectorTiltDeg"), geom.detectorTiltDeg);

    QJsonObject geomObj;
    geomObj.insert(QStringLiteral("geomCalibVersion"), geomVer);
    geomObj.insert(QStringLiteral("sodMm"), geom.sodMm);
    geomObj.insert(QStringLiteral("sddMm"), geom.sddMm);
    geomObj.insert(QStringLiteral("tx"), txObj);
    geomObj.insert(QStringLiteral("detector"), detObj);

    QJsonObject traj;
    traj.insert(QStringLiteral("plannedProjectionCount"), plannedCount);
    traj.insert(QStringLiteral("projsPerTurn"), projsPerTurn);
    traj.insert(QStringLiteral("plannedStartAngleDeg"), geom.startAngleDeg);
    traj.insert(QStringLiteral("plannedAngularSpanDeg"), spanDeg);
    traj.insert(QStringLiteral("rotationDir"), QStringLiteral("CW"));
    traj.insert(QStringLiteral("angleZeroRef"), QStringLiteral("TR_Home_0deg"));

    QJsonObject intObj;
    intObj.insert(QStringLiteral("domain"), QStringLiteral("LineIntegral"));
    intObj.insert(QStringLiteral("pixelType"), QStringLiteral("Float32"));
    intObj.insert(QStringLiteral("storageContainer"), QStringLiteral("raw"));
    intObj.insert(QStringLiteral("endianness"), QStringLiteral("Little"));
    intObj.insert(QStringLiteral("headerBytes"), 0);
    intObj.insert(QStringLiteral("validBits"), 32);
    intObj.insert(QStringLiteral("appliedCorrections"),
                  QJsonObject{{QStringLiteral("offsetApplied"), true},
                              {QStringLiteral("gainApplied"), true},
                              {QStringLiteral("defectMapApplied"), true}});

    QJsonObject vp;
    vp.insert(QStringLiteral("txDriftToleranceMm"), txDriftTolMm);
    vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.0);
    vp.insert(QStringLiteral("angleDeviationToleranceDeg"), 0.0);

    QJsonObject root;
    root.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
    root.insert(QStringLiteral("schemaVersion"), 1);
    root.insert(QStringLiteral("runId"), runId);
    root.insert(QStringLiteral("scanKind"),
                geom.txOffset.enabled ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT"));
    root.insert(QStringLiteral("plannedTrajectory"), traj);
    root.insert(QStringLiteral("geometry"), geomObj);
    root.insert(QStringLiteral("intensity"), intObj);
    root.insert(QStringLiteral("validationPolicy"), vp);
    return root;
}

std::vector<float> extractFullVolume(const LeapIncrementalReconSession &sess) {
    const int nx = sess.volumeNx(), ny = sess.volumeNy(), nz = sess.volumeNz();
    std::vector<float> vol(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    std::vector<float> sl;
    for (int iz = 0; iz < nz; ++iz) {
        if (sess.copySliceFloat32(iz, &sl)) {
            std::memcpy(vol.data() + static_cast<std::size_t>(iz) * ny * nx, sl.data(), sl.size() * sizeof(float));
        }
    }
    return vol;
}

} // namespace

TEST(CtReconStreaming, SessionV1FixturesAndStrictIntegrityVerification) {
    const QString fixtureRoot = QStringLiteral(CTSTUDIO_SOURCE_DIR "/tests/fixtures/recon_session_v1");
    const QString txDir = fixtureRoot + QStringLiteral("/tx_offset_cbct_minimal");
    const QString helDir = fixtureRoot + QStringLiteral("/helical_minimal");

    CommittedStreamProjectionSource txSrc;
    QString err;
    ASSERT_TRUE(txSrc.open(txDir, &err)) << err.toStdString();
    EXPECT_EQ(txSrc.header().detector.modeId, QStringLiteral("Mode2_2x2_Example"));
    EXPECT_EQ(txSrc.header().detector.binX, 2);
    EXPECT_EQ(txSrc.header().detector.binY, 2);
    EXPECT_NEAR(txSrc.header().txOffset.mechanicalOffsetMm(), 25.0, 1e-6);
    EXPECT_NEAR(txSrc.header().txOffset.effectiveTauMm(), 25.0, 1e-6);
    EXPECT_NEAR(txSrc.header().detector.effectiveCenterColPx(), 3.65, 1e-6); // 3.5 + 0.15, NO TX mixed in!
    const FinalManifestVerification mv1 = txSrc.verifyFinalManifestIntegrity(true);
    EXPECT_TRUE(mv1.ok) << mv1.errorText.toStdString();
    EXPECT_TRUE(mv1.publishable) << mv1.errorText.toStdString();

    // Dark/flat loaded cleanly because offsetApplied=false, gainApplied=false
    std::vector<float> dark, flat;
    ASSERT_TRUE(txSrc.loadFrozenDarkField(&dark, &err));
    ASSERT_TRUE(txSrc.loadFrozenFlatField(&flat, &err));
    EXPECT_EQ(dark.size(), 64u);
    EXPECT_EQ(flat.size(), 64u);

    // Helical fixture: offsetApplied=true -> dark field MUST NOT be re-applied (empty vector returned!)
    CommittedStreamProjectionSource helSrc;
    ASSERT_TRUE(helSrc.open(helDir, &err)) << err.toStdString();
    EXPECT_EQ(helSrc.header().modality, ReconModality::Helical);
    EXPECT_NEAR(helSrc.header().helical.initialDzMinusSzMm(), 12.5, 1e-6);
    EXPECT_EQ(helSrc.header().helical.zReferenceConvention, ZReferenceConvention::FirstFrame);
    std::vector<float> helDark, helFlat;
    ASSERT_TRUE(helSrc.loadFrozenDarkField(&helDark, &err));
    ASSERT_TRUE(helSrc.loadFrozenFlatField(&helFlat, &err));
    EXPECT_TRUE(helDark.empty()); // Prevent duplicate dark subtraction!
    EXPECT_EQ(helFlat.size(), 64u);
    const FinalManifestVerification mv2 = helSrc.verifyFinalManifestIntegrity(true);
    EXPECT_TRUE(mv2.ok && mv2.publishable) << mv2.errorText.toStdString();

    // OfflineDatasetProjectionSource transparently wraps v1 directories
    OfflineDatasetProjectionSource offSrc;
    ASSERT_TRUE(offSrc.open(txDir, &err)) << err.toStdString();
    EXPECT_FALSE(offSrc.isLegacyOfflineOnly());
    EXPECT_EQ(offSrc.watermark().committedContiguousCount, 4);

    // Verify principalPointOutputPx mismatch is rejected (never double-count crop offset)
    QTemporaryDir badDir;
    ASSERT_TRUE(badDir.isValid());
    QFile srcJson(txDir + QStringLiteral("/scan_session.json"));
    ASSERT_TRUE(srcJson.open(QIODevice::ReadOnly));
    QJsonObject badObj = QJsonDocument::fromJson(srcJson.readAll()).object();
    QJsonObject gObj = badObj.value(QStringLiteral("geometry")).toObject();
    QJsonObject dObj = gObj.value(QStringLiteral("detector")).toObject();
    dObj.insert(QStringLiteral("principalPointOutputPx"), QJsonArray{7.5, 7.5}); // Forgot ROI crop (4,4)!
    gObj.insert(QStringLiteral("detector"), dObj);
    badObj.insert(QStringLiteral("geometry"), gObj);
    writeBytesChecked(badDir.filePath(QStringLiteral("scan_session.json")),
                      QJsonDocument(badObj).toJson(QJsonDocument::Indented));
    CommittedStreamProjectionSource badSrc;
    QString badErr;
    EXPECT_FALSE(badSrc.open(badDir.path(), &badErr));
    EXPECT_TRUE(badErr.contains(QStringLiteral("principalPointOutputPx")));

    // Verify TX sign + flipX single-application rule
    TxOffsetConfig txFlip;
    txFlip.enabled = true;
    txFlip.txCenterMm = 100.0;
    txFlip.txActualMm = 130.0;
    txFlip.txSignToDetectorU = 1;
    txFlip.detectorFlipX = true;
    txFlip.txSignAppliedInOutputCoords = false;
    EXPECT_NEAR(txFlip.effectiveTauMm(), -30.0, 1e-6);
    txFlip.txSignAppliedInOutputCoords = true;
    EXPECT_NEAR(txFlip.effectiveTauMm(), +30.0, 1e-6);
}

TEST(CtReconStreaming, PartialJsonlOutOfOrderDedupConflictAndIndependentSessions) {
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());

    ReconGeometry geom;
    geom.detCols = 16;
    geom.detRows = 16;
    geom.sodMm = 200.0;
    geom.sddMm = 400.0;
    geom.pixelWidthMm = 1.0;
    geom.pixelHeightMm = 1.0;
    geom.voxelWidthMm = 0.5;
    geom.voxelHeightMm = 0.5;
    geom.uCorPx = 7.5;
    geom.vCenterPx = 7.5;

    SessionWriterHelper w;
    w.runDir = tmp.path();
    w.writeSessionJson(buildCbctSessionJson(QStringLiteral("run_proto_01"), geom, 5, 5, 360.0));

    auto src = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(src->open(tmp.path(), &err)) << err.toStdString();

    const std::vector<float> frame(16u * 16u, 0.1f);
    // Out-of-order: 1, 2, 4 arrive first (3 is missing!)
    const auto r1 = w.appendProjectionFloat32Raw(1, frame, 16, 16, 0.0, 0.0, 0.0, 0.0);
    const auto r2 = w.appendProjectionFloat32Raw(2, frame, 16, 16, 72.0, 0.0, 0.0, 0.0);
    w.appendProjectionFloat32Raw(4, frame, 16, 16, 216.0, 0.0, 0.0, 0.0);

    ProjectionSourceWatermark wm;
    ASSERT_TRUE(src->refresh(&wm, &err)) << err.toStdString();
    EXPECT_EQ(wm.committedUniqueCount, 3);
    EXPECT_EQ(wm.committedContiguousCount, 2);
    ASSERT_EQ(wm.missingIndices.size(), 1);
    EXPECT_EQ(wm.missingIndices[0], 3);

    // Retransmit exact duplicate #2 -> idempotent dedup
    w.appendRawRecordLine(r2, false);
    ASSERT_TRUE(src->refresh(&wm, &err)) << err.toStdString();
    EXPECT_FALSE(wm.hasConflict);
    EXPECT_EQ(wm.committedUniqueCount, 3);

    // Half-written trailing JSONL line (receiver mid-write without '\n') -> safely ignored!
    {
        QFile jf(QDir(tmp.path()).filePath(QStringLiteral("projections.committed.jsonl")));
        ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
        const QByteArray halfLine = R"({"schemaVersion":1,"runId":"run_proto_01","projectionIn)";
        ASSERT_EQ(jf.write(halfLine), halfLine.size());
    }
    ASSERT_TRUE(src->refresh(&wm, &err)) << err.toStdString();
    EXPECT_FALSE(wm.hasConflict);
    EXPECT_TRUE(wm.ignoredTrailingPartialLine);
    EXPECT_EQ(wm.committedContiguousCount, 2);

    // Finish flushing that line by truncating the simulated partial write and appending valid #3 and #5
    {
        const QString p = QDir(tmp.path()).filePath(QStringLiteral("projections.committed.jsonl"));
        QFile jf(p);
        ASSERT_TRUE(jf.open(QIODevice::ReadOnly));
        QByteArray content = jf.readAll();
        jf.close();
        const int lastNl = content.lastIndexOf('\n');
        content.truncate(lastNl + 1);
        writeBytesChecked(p, content);
    }
    w.appendProjectionFloat32Raw(3, frame, 16, 16, 144.0, 0.0, 0.0, 0.0);
    w.appendProjectionFloat32Raw(5, frame, 16, 16, 288.0, 0.0, 0.0, 0.0);
    ASSERT_TRUE(src->refresh(&wm, &err)) << err.toStdString();
    EXPECT_FALSE(wm.ignoredTrailingPartialLine);
    EXPECT_EQ(wm.committedContiguousCount, 5);
    EXPECT_TRUE(wm.missingIndices.isEmpty());

    // Two independent sessions over the SAME projection source have decoupled Processed progress!
    ReconRoiBox roi{-3.0, 3.0, -3.0, 3.0, -1.0, 1.0};
    IncrementalSessionOptions opts;
    LeapIncrementalReconSession sessA, sessB;
    ASSERT_TRUE(sessA.open(src, roi, opts, &err)) << err.toStdString();
    ASSERT_TRUE(sessB.open(src, roi, opts, &err)) << err.toStdString();
    const auto stepA = sessA.stepIncremental();
    EXPECT_TRUE(stepA.ok);
    EXPECT_EQ(sessA.progress().processedUpToIndex, 5);
    EXPECT_EQ(sessB.progress().processedUpToIndex, 0); // Completely independent!

    // Forged publishable=true when a projection has untrusted pose must be rejected!
    w.writeFinalJson(QStringLiteral("Completed"), 5, /*publishableFlag=*/true);
    EXPECT_TRUE(src->verifyFinalManifestIntegrity(true).publishable);

    // Now inject a conflict on #1 with changed poseTrusted (same sha256!) -> must trigger Conflict!
    CommittedProjectionRecord r1Conflict = r1;
    r1Conflict.poseTrusted = false;
    w.appendRawRecordLine(r1Conflict, false);
    EXPECT_FALSE(src->refresh(&wm, &err));
    EXPECT_TRUE(wm.hasConflict);
    EXPECT_FALSE(src->verifyFinalManifestIntegrity(true).publishable);
}

TEST(CtReconStreaming, OnlineVsOfflineCbctNonUniformSeamMultiTurnBatchSizesAndLowMemory) {
    ReconGeometry geom;
    geom.modality = ReconModality::ConeBeam;
    geom.sodMm = 200.0;
    geom.sddMm = 400.0;
    geom.detCols = 96;
    geom.detRows = 64;
    geom.pixelWidthMm = 1.0;
    geom.pixelHeightMm = 1.0;
    geom.voxelWidthMm = 0.5;
    geom.voxelHeightMm = 0.5;
    geom.uCorPx = 47.5;
    geom.vCenterPx = 31.5;

    const ReconRoiBox roi{-22.0, 22.0, -22.0, 22.0, -6.0, 6.0};
    const int nx = roi.nx(geom.voxelWidthMm);
    const int ny = roi.ny(geom.voxelWidthMm);
    const int nz = roi.nz(geom.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              geom.voxelWidthMm, geom.voxelHeightMm);

    LeapReconBackend leap;

    struct CaseSpec {
        QString name;
        int nViews;
        int projsPerTurn;
        double spanDeg;
        bool nonUniform;
        bool closedSeam;
        int batchSize;
        std::uint64_t memCapBytes;
    };
    const std::vector<CaseSpec> cases = {
        {QStringLiteral("nonuniform_open360_b11"), 48, 48, 360.0, true, false, 11, 0},
        {QStringLiteral("closed_seam360_b13"), 49, 48, 360.0, false, true, 13, 0},
        {QStringLiteral("multiturn540_b17"), 72, 48, 540.0, true, false, 17, 0},
        {QStringLiteral("low_vram_cap_b16"), 48, 48, 360.0, false, false, 16, static_cast<std::uint64_t>(nx) * ny * 8 * sizeof(float)},
    };

    for (const auto &cs : cases) {
        ReconGeometry gCase = geom;
        gCase.totalFrames = cs.nViews;
        gCase.projsPerTurn = cs.projsPerTurn;
        gCase.angularSpanDeg = cs.spanDeg;
        gCase.anglesDeg.resize(static_cast<std::size_t>(cs.nViews));
        for (int i = 0; i < cs.nViews; ++i) {
            double ang = cs.closedSeam
                             ? (360.0 * static_cast<double>(i) / static_cast<double>(cs.nViews - 1))
                             : (cs.spanDeg * static_cast<double>(i) / static_cast<double>(cs.nViews));
            if (cs.nonUniform && i > 0 && i < cs.nViews - 1) {
                ang += 0.35 * std::sin(0.7 * static_cast<double>(i));
            }
            gCase.anglesDeg[static_cast<std::size_t>(i)] = ang;
        }

        const ForwardProjectResult fp = leap.forwardProjectVolume(gCase, roi, phantom, HardwareProfile::Balanced);
        ASSERT_TRUE(fp.ok) << cs.name.toStdString() << ": " << fp.errorText.toStdString();
        const std::vector<float> &simProj = fp.projections;
        QString err;

        QTemporaryDir runDir, outOnline, outOffline;
        ASSERT_TRUE(runDir.isValid() && outOnline.isValid() && outOffline.isValid());
        SessionWriterHelper w;
        w.runDir = runDir.path();
        w.writeSessionJson(buildCbctSessionJson(cs.name, gCase, cs.nViews, cs.projsPerTurn, cs.spanDeg));

        auto onlineSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(onlineSrc->open(runDir.path(), &err)) << err.toStdString();

        IncrementalSessionOptions onlineOpts;
        onlineOpts.exportOpts.outputDir = outOnline.path();
        onlineOpts.exportOpts.bitDepth = OutputBitDepth::Float32;
        onlineOpts.maxResidentVolumeBytesOverride = cs.memCapBytes;

        LeapIncrementalReconSession onlineSess;
        ASSERT_TRUE(onlineSess.open(onlineSrc, roi, onlineOpts, &err)) << err.toStdString();

        const std::size_t frameN = static_cast<std::size_t>(geom.detRows) * geom.detCols;
        int midScanReusableViews = 0;
        for (int start = 0; start < cs.nViews; start += cs.batchSize) {
            const int end = std::min(cs.nViews, start + cs.batchSize);
            for (int i = start; i < end; ++i) {
                std::vector<float> f(simProj.begin() + static_cast<std::size_t>(i) * frameN,
                                     simProj.begin() + static_cast<std::size_t>(i + 1) * frameN);
                w.appendProjectionFloat32Raw(i + 1, f, geom.detCols, geom.detRows,
                                             gCase.anglesDeg[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
            }
            const auto st = onlineSess.stepIncremental();
            ASSERT_TRUE(st.ok) << cs.name.toStdString() << ": " << st.errorText.toStdString();
            if (end < cs.nViews) {
                // Verify real reusable official computation already happened mid-scan!
                midScanReusableViews = st.progress.reusableOfficialViewsCommitted;
                // Preview slice is available mid-scan and marked non-final
                const auto pv = onlineSess.getPreviewSlice(roi.zMinMm + 0.5 * geom.voxelHeightMm);
                EXPECT_TRUE(pv.ok);
                EXPECT_FALSE(pv.isFinalOfficial);
            }
        }
        EXPECT_GT(midScanReusableViews, 0) << cs.name.toStdString();

        w.writeFinalJson(QStringLiteral("Completed"), cs.nViews, true);
        const auto finOnline = onlineSess.finalizeAndVerify();
        ASSERT_TRUE(finOnline.ok && finOnline.publishable) << cs.name.toStdString() << ": " << finOnline.errorText.toStdString();
        EXPECT_TRUE(finOnline.reusedIncrementalWork);
        if (cs.memCapBytes > 0) {
            EXPECT_FALSE(onlineSess.pendingWork().pendingSlabIndices.isEmpty());
            EXPECT_TRUE(finOnline.triggeredBackfillOrRecompute);
        }

        // Offline single-shot on exact same directory
        auto offlineSrc = std::make_shared<OfflineDatasetProjectionSource>();
        ASSERT_TRUE(offlineSrc->open(runDir.path(), &err)) << err.toStdString();
        IncrementalSessionOptions offlineOpts;
        offlineOpts.exportOpts.outputDir = outOffline.path();
        offlineOpts.exportOpts.bitDepth = OutputBitDepth::Float32;
        LeapIncrementalReconSession offlineSess;
        ASSERT_TRUE(offlineSess.open(offlineSrc, roi, offlineOpts, &err)) << err.toStdString();
        const auto finOffline = offlineSess.finalizeAndVerify();
        ASSERT_TRUE(finOffline.ok && finOffline.publishable) << finOffline.errorText.toStdString();

        const auto volOnline = extractFullVolume(onlineSess);
        const auto volOffline = extractFullVolume(offlineSess);
        const CompareMetrics cm = compareVolumes(volOnline, volOffline);
        EXPECT_LT(cm.relL2, 1e-4) << cs.name.toStdString() << " relL2=" << cm.relL2;
        EXPECT_LT(cm.maxAbs, 5e-4 * std::max(1e-6, cm.peakRef)) << cs.name.toStdString();
        EXPECT_GT(cm.pearson, 0.999999) << cs.name.toStdString();

        // Also check phantom recovery accuracy (pin > background cylinder > air)
        const int midZ = nz / 2;
        const int pinIx = static_cast<int>(std::floor((7.0 - roi.xMinMm) / geom.voxelWidthMm));
        const int pinIy = static_cast<int>(std::floor((-5.0 - roi.yMinMm) / geom.voxelWidthMm));
        const float pinVal = volOnline[(static_cast<std::size_t>(midZ) * ny + pinIy) * nx + pinIx];
        const float cylVal = volOnline[(static_cast<std::size_t>(midZ) * ny + (ny / 2)) * nx + (nx / 2)];
        const float airVal = volOnline[(static_cast<std::size_t>(midZ) * ny + 2) * nx + 2];
        EXPECT_GT(pinVal, cylVal * 1.8f) << cs.name.toStdString();
        EXPECT_GT(cylVal, airVal + 0.010f) << cs.name.toStdString();
    }
}

TEST(CtReconStreaming, TxOffsetPositiveNegativeZeroWithFlipCropAndDriftGuard) {
    const int nViews = 60;
    const ReconRoiBox roi{-22.0, 22.0, -22.0, 22.0, -4.0, 4.0};
    const double voxW = 0.5, voxH = 0.5;
    const int nx = roi.nx(voxW), ny = roi.ny(voxW), nz = roi.nz(voxH);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              voxW, voxH, 19.0, 8.0, -4.0);
    LeapReconBackend leap;

    struct TxCase {
        QString name;
        double txActualMm;
        int txSign;
        bool flipX;
        int roiX;
        double corResidualPx;
    };
    const std::vector<TxCase> cases = {
        {QStringLiteral("tx_zero"), 120.0, +1, false, 0, 0.0},
        {QStringLiteral("tx_pos_12mm"), 132.0, +1, false, 6, 0.25},
        {QStringLiteral("tx_neg_12mm_flipX"), 108.0, +1, true, 6, -0.20},
    };

    for (const auto &tc : cases) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0;
        g.sddMm = 400.0;
        g.detCols = 80;
        g.detRows = 48;
        g.pixelWidthMm = 1.0;
        g.pixelHeightMm = 1.0;
        g.voxelWidthMm = voxW;
        g.voxelHeightMm = voxH;
        g.uCorPx = 39.5 + tc.corResidualPx;
        g.vCenterPx = 23.5;
        g.totalFrames = nViews;
        g.projsPerTurn = nViews;
        g.angularSpanDeg = 360.0;
        g.txOffset.enabled = true;
        g.txOffset.txCenterMm = 120.0;
        g.txOffset.txActualMm = tc.txActualMm;
        g.txOffset.txSignToDetectorU = tc.txSign;
        g.txOffset.detectorFlipX = tc.flipX;
        g.txOffset.txSignAppliedInOutputCoords = false;
        g.offsetScan = (std::abs(g.txOffset.effectiveTauMm()) > 1e-4);

        // Forward-project with the exact TX `tau` geometry via LEAP
        const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
        ASSERT_TRUE(fp.ok) << tc.name.toStdString() << ": " << fp.errorText.toStdString();
        const std::vector<float> &simProj = fp.projections;
        QString err;

        QTemporaryDir runDir;
        ASSERT_TRUE(runDir.isValid());
        SessionWriterHelper w;
        w.runDir = runDir.path();
        w.writeSessionJson(buildCbctSessionJson(tc.name, g, nViews, nViews, 360.0,
                                                tc.flipX, tc.roiX, 2, tc.corResidualPx,
                                                QStringLiteral("tx-calib-v2"), /*txDriftTolMm=*/0.05));

        auto onlineSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(onlineSrc->open(runDir.path(), &err)) << err.toStdString();
        EXPECT_NEAR(onlineSrc->header().txOffset.effectiveTauMm(), g.txOffset.effectiveTauMm(), 1e-6);
        EXPECT_NEAR(onlineSrc->header().detector.effectiveCenterColPx(), g.uCorPx, 1e-6);

        IncrementalSessionOptions opts;
        LeapIncrementalReconSession onlineSess;
        ASSERT_TRUE(onlineSess.open(onlineSrc, roi, opts, &err)) << err.toStdString();

        const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
        const std::vector<double> angles = g.effectiveAnglesDeg();
        for (int start = 0; start < nViews; start += 15) {
            const int end = std::min(nViews, start + 15);
            for (int i = start; i < end; ++i) {
                std::vector<float> f(simProj.begin() + static_cast<std::size_t>(i) * frameN,
                                     simProj.begin() + static_cast<std::size_t>(i + 1) * frameN);
                w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows,
                                             angles[static_cast<std::size_t>(i)], 0.0, 0.0, tc.txActualMm);
            }
            ASSERT_TRUE(onlineSess.stepIncremental().ok);
        }
        w.writeFinalJson(QStringLiteral("Completed"), nViews, true);
        const auto finOnline = onlineSess.finalizeAndVerify();
        ASSERT_TRUE(finOnline.ok && finOnline.publishable) << tc.name.toStdString() << ": " << finOnline.errorText.toStdString();

        // Offline comparison
        auto offlineSrc = std::make_shared<OfflineDatasetProjectionSource>();
        ASSERT_TRUE(offlineSrc->open(runDir.path(), &err));
        LeapIncrementalReconSession offlineSess;
        ASSERT_TRUE(offlineSess.open(offlineSrc, roi, opts, &err));
        ASSERT_TRUE(offlineSess.finalizeAndVerify().publishable);

        const auto volOn = extractFullVolume(onlineSess);
        const auto volOff = extractFullVolume(offlineSess);
        const CompareMetrics cm = compareVolumes(volOn, volOff);
        EXPECT_LT(cm.relL2, 1e-4) << tc.name.toStdString();
        EXPECT_GT(cm.pearson, 0.999999) << tc.name.toStdString();

        // Verify phantom pin position & contrast under TX tau (proves correct tau sign & zero double-counting)
        const int midZ = nz / 2;
        const int pinIx = static_cast<int>(std::floor((8.0 - roi.xMinMm) / voxW));
        const int pinIy = static_cast<int>(std::floor((-4.0 - roi.yMinMm) / voxW));
        const float pinVal = volOn[(static_cast<std::size_t>(midZ) * ny + pinIy) * nx + pinIx];
        const float cylVal = volOn[(static_cast<std::size_t>(midZ) * ny + (ny / 2)) * nx + (nx / 2)];
        EXPECT_GT(pinVal, cylVal * 1.6f) << tc.name.toStdString() << " pin=" << pinVal << " cyl=" << cylVal;
    }
}

TEST(CtReconStreaming, HelicalIncrementalSlabSchedulingAdjacentFramesAndDualAxisSync) {
    // 2-turn helical scan with fixed FirstFrame Z origin and non-zero initial (dz - sz) = +15 mm
    const int projsPerTurn = 48;
    const int totalFrames = 96;
    const double pitchMm = 20.0;
    const int detCols = 64, detRows = 48;
    const double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5;
    const double szOrigin = 50.0, dzOrigin = 65.0; // Initial delta = +15.0 mm preserved!

    QJsonObject helObj;
    helObj.insert(QStringLiteral("enabled"), true);
    helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
    helObj.insert(QStringLiteral("plannedTurns"), 2.0);
    helObj.insert(QStringLiteral("helicalDir"), QStringLiteral("Upward"));
    helObj.insert(QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame"));
    helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
    helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
    helObj.insert(QStringLiteral("szToObjectZSign"), 1);

    ReconGeometry g;
    g.modality = ReconModality::Helical;
    g.sodMm = sod;
    g.sddMm = sdd;
    g.detCols = detCols;
    g.detRows = detRows;
    g.pixelWidthMm = psize;
    g.pixelHeightMm = psize;
    g.voxelWidthMm = vox;
    g.voxelHeightMm = vox;
    g.uCorPx = 31.5;
    g.vCenterPx = 23.5;

    QJsonObject sessObj = buildCbctSessionJson(QStringLiteral("helical_stream_01"), g, totalFrames, projsPerTurn, 720.0);
    sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
    QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
    traj.insert(QStringLiteral("helical"), helObj);
    sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
    QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
    vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
    sessObj.insert(QStringLiteral("validationPolicy"), vp);

    // Analytic line integrals of a cylinder centered at (0,0) radius 12 mm for all 96 helical views
    std::vector<std::vector<float>> views(static_cast<std::size_t>(totalFrames),
                                          std::vector<float>(static_cast<std::size_t>(detRows) * detCols, 0.0f));
    for (int k = 0; k < totalFrames; ++k) {
        for (int r = 0; r < detRows; ++r) {
            for (int c = 0; c < detCols; ++c) {
                const double u = (static_cast<double>(c) - 31.5) * psize;
                const double s = sod * u / std::sqrt(sdd * sdd + u * u);
                if (std::abs(s) < 12.0) {
                    const double chord = 2.0 * std::sqrt(12.0 * 12.0 - s * s);
                    views[static_cast<std::size_t>(k)][static_cast<std::size_t>(r) * detCols + c] =
                        static_cast<float>(0.025 * chord);
                }
            }
        }
    }

    QTemporaryDir runDir;
    ASSERT_TRUE(runDir.isValid());
    SessionWriterHelper w;
    w.runDir = runDir.path();
    w.writeSessionJson(sessObj);

    auto onlineSrc = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(onlineSrc->open(runDir.path(), &err)) << err.toStdString();

    const ReconRoiBox roi{-15.0, 15.0, -15.0, 15.0, 14.0, 24.0};
    IncrementalSessionOptions opts;
    auto onlineSess = createIncrementalReconSession(ReconModality::Helical);
    ASSERT_NE(onlineSess, nullptr);
    ASSERT_TRUE(onlineSess->open(onlineSrc, roi, opts, &err)) << err.toStdString();

    int midScanCompletedSlabs = 0;
    const double dzStep = pitchMm / static_cast<double>(projsPerTurn);
    for (int start = 0; start < totalFrames; start += 24) {
        const int end = std::min(totalFrames, start + 24);
        for (int k = start; k < end; ++k) {
            const double ang = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double sz = szOrigin + dzStep * static_cast<double>(k);
            const double dz = dzOrigin + dzStep * static_cast<double>(k);
            w.appendProjectionFloat32Raw(k + 1, views[static_cast<std::size_t>(k)], detCols, detRows, ang, sz, dz, 0.0);
        }
        const auto st = onlineSess->stepIncremental();
        ASSERT_TRUE(st.ok) << st.errorText.toStdString();
        if (end < totalFrames) {
            midScanCompletedSlabs = std::max(midScanCompletedSlabs, st.progress.reusableOfficialSlabsCompleted);
        }
    }
    w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    const auto finOnline = onlineSess->finalizeAndVerify();
    ASSERT_TRUE(finOnline.ok && finOnline.publishable) << finOnline.errorText.toStdString();

    // Offline comparison on the exact same directory
    auto offlineSrc = std::make_shared<OfflineDatasetProjectionSource>();
    ASSERT_TRUE(offlineSrc->open(runDir.path(), &err));
    HelicalIncrementalReconSession offlineSess;
    ASSERT_TRUE(offlineSess.open(offlineSrc, roi, opts, &err));
    const auto finOffline = offlineSess.finalizeAndVerify();
    ASSERT_TRUE(finOffline.ok && finOffline.publishable);

    auto *helOnline = dynamic_cast<HelicalIncrementalReconSession *>(onlineSess.get());
    ASSERT_NE(helOnline, nullptr);
    std::vector<float> slOn, slOff;
    ASSERT_TRUE(helOnline->copySliceFloat32(helOnline->volumeNz() / 2, &slOn));
    ASSERT_TRUE(offlineSess.copySliceFloat32(offlineSess.volumeNz() / 2, &slOff));
    const CompareMetrics cm = compareVolumes(slOn, slOff);
    EXPECT_LT(cm.relL2, 1e-6);

    // SZ/DZ desynchronization beyond tolerance must block publication!
    QTemporaryDir desyncDir;
    ASSERT_TRUE(desyncDir.isValid());
    SessionWriterHelper wBad;
    wBad.runDir = desyncDir.path();
    wBad.writeSessionJson(sessObj);
    for (int k = 0; k < totalFrames; ++k) {
        const double ang = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
        const double sz = szOrigin + dzStep * static_cast<double>(k);
        const double dz = dzOrigin + dzStep * static_cast<double>(k) + (k == 40 ? 0.50 : 0.0); // > 0.05 mm!
        wBad.appendProjectionFloat32Raw(k + 1, views[static_cast<std::size_t>(k)], detCols, detRows, ang, sz, dz, 0.0);
    }
    wBad.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    CommittedStreamProjectionSource badSrc;
    ASSERT_TRUE(badSrc.open(desyncDir.path(), &err));
    EXPECT_GT(badSrc.watermark().outOfTolerancePoseCount, 0);
    EXPECT_FALSE(badSrc.verifyFinalManifestIntegrity(true).publishable);
}

TEST(CtReconStreaming, RestartReplayNoDoubleAccumulationCalibChangeAndAbort) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 32;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 15.5;
    g.totalFrames = 36;
    g.projsPerTurn = 36;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -2.0, 2.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::vector<float> &simProj = fp.projections;
    QString err;

    QTemporaryDir runDir, outDir, outRefDir;
    ASSERT_TRUE(runDir.isValid() && outDir.isValid() && outRefDir.isValid());
    SessionWriterHelper w;
    w.runDir = runDir.path();
    const QJsonObject baseSess = buildCbctSessionJson(QStringLiteral("run_restart_01"), g, 36, 36, 360.0,
                                                      false, 0, 0, 0.0, QStringLiteral("calib-v1"));
    w.writeSessionJson(baseSess);

    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();
    for (int i = 0; i < 18; ++i) {
        std::vector<float> f(simProj.begin() + static_cast<std::size_t>(i) * frameN,
                             simProj.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
    }

    // First process runs views 1..18, then "crashes"
    {
        auto src1 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src1->open(runDir.path(), &err));
        IncrementalSessionOptions opts;
        opts.exportOpts.outputDir = outDir.path();
        opts.exportOpts.bitDepth = OutputBitDepth::Float32;
        LeapIncrementalReconSession s1;
        ASSERT_TRUE(s1.open(src1, roi, opts, &err));
        ASSERT_TRUE(s1.stepIncremental().ok);
        EXPECT_EQ(s1.progress().processedUpToIndex, 17); // 1-view lookahead
    }

    // Remaining views 19..36 arrive; new process restarts on same runDir + outDir
    for (int i = 18; i < 36; ++i) {
        std::vector<float> f(simProj.begin() + static_cast<std::size_t>(i) * frameN,
                             simProj.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
    }
    w.writeFinalJson(QStringLiteral("Completed"), 36, true);

    auto srcRestart = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcRestart->open(runDir.path(), &err));
    IncrementalSessionOptions optsRestart;
    optsRestart.exportOpts.outputDir = outDir.path();
    optsRestart.exportOpts.bitDepth = OutputBitDepth::Float32;
    LeapIncrementalReconSession sRestart;
    ASSERT_TRUE(sRestart.open(srcRestart, roi, optsRestart, &err)) << err.toStdString();
    const auto finRestart = sRestart.finalizeAndVerify();
    ASSERT_TRUE(finRestart.ok && finRestart.publishable) << finRestart.errorText.toStdString();

    // Compare restarted volume vs clean offline volume -> ZERO double-accumulation!
    auto srcRef = std::make_shared<OfflineDatasetProjectionSource>();
    ASSERT_TRUE(srcRef->open(runDir.path(), &err));
    IncrementalSessionOptions optsRef;
    optsRef.exportOpts.outputDir = outRefDir.path();
    optsRef.exportOpts.bitDepth = OutputBitDepth::Float32;
    LeapIncrementalReconSession sRef;
    ASSERT_TRUE(sRef.open(srcRef, roi, optsRef, &err));
    ASSERT_TRUE(sRef.finalizeAndVerify().publishable);
    const CompareMetrics cm = compareVolumes(extractFullVolume(sRestart), extractFullVolume(sRef));
    EXPECT_LT(cm.relL2, 1e-4);

    // Mutate geomCalibVersion -> reopening on same outDir MUST fail with Conflict!
    QJsonObject mutated = baseSess;
    QJsonObject gm = mutated.value(QStringLiteral("geometry")).toObject();
    gm.insert(QStringLiteral("geomCalibVersion"), QStringLiteral("calib-v2-changed"));
    mutated.insert(QStringLiteral("geometry"), gm);
    w.writeSessionJson(mutated);
    auto srcMut = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcMut->open(runDir.path(), &err));
    LeapIncrementalReconSession sMut;
    QString mutErr;
    EXPECT_FALSE(sMut.open(srcMut, roi, optsRestart, &mutErr));
    EXPECT_EQ(sMut.state(), SessionRunState::Conflict);

    // Aborted session must NEVER publish official result
    QTemporaryDir abortDir, abortOut;
    ASSERT_TRUE(abortDir.isValid() && abortOut.isValid());
    SessionWriterHelper wAb;
    wAb.runDir = abortDir.path();
    wAb.writeSessionJson(buildCbctSessionJson(QStringLiteral("run_abort_01"), g, 36, 36, 360.0));
    for (int i = 0; i < 10; ++i) {
        std::vector<float> f(simProj.begin() + static_cast<std::size_t>(i) * frameN,
                             simProj.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wAb.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
    }
    wAb.writeFinalJson(QStringLiteral("Aborted"), 36, false, QStringLiteral("User pressed E-Stop"));
    auto srcAb = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcAb->open(abortDir.path(), &err));
    IncrementalSessionOptions optsAb;
    optsAb.exportOpts.outputDir = abortOut.path();
    LeapIncrementalReconSession sAb;
    ASSERT_TRUE(sAb.open(srcAb, roi, optsAb, &err));
    const auto finAb = sAb.finalizeAndVerify();
    EXPECT_FALSE(finAb.publishable);
    EXPECT_EQ(finAb.state, SessionRunState::Aborted);
    EXPECT_FALSE(QFileInfo::exists(abortOut.filePath(QStringLiteral("recon_metadata.json"))));
}

TEST(CtReconStreaming, CorrectedCountsU16MatchesNormalizedFloatAndMissingScaleWaits) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 32;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 15.5;
    g.totalFrames = 36;
    g.projsPerTurn = 36;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -2.0, 2.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::vector<float> &simProj = fp.projections;
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto writeTypedProjection = [](SessionWriterHelper &w, int idx1, const QByteArray &bytes,
                                   const QString &pixFmt, int width, int height, double angleDeg) {
        const QString rel = QStringLiteral("Projections/Proj_%1.raw").arg(idx1, 6, 10, QLatin1Char('0'));
        writeBytesChecked(QDir(w.runDir).filePath(rel), bytes);
        CommittedProjectionRecord r;
        r.schemaVersion = 1;
        r.runId = w.runId;
        r.projectionIndex = idx1;
        r.sourceFrameFirst = idx1;
        r.sourceFrameLast = idx1;
        r.averagedFrames = 1;
        r.aggregationVersion = QStringLiteral("corr-v1");
        r.relativePath = rel;
        r.pixelFormat = pixFmt;
        r.storageContainer = QStringLiteral("raw");
        r.width = width;
        r.height = height;
        r.byteLength = bytes.size();
        r.sha256 = sha256Hex(bytes);
        r.appliedCorrections = {true, true, true};
        r.cumulativeAngleDeg = angleDeg;
        r.poseSource = PoseSource::Measured;
        r.poseTrusted = true;
        w.appendRawRecordLine(r, false);
    };

    // 1) CorrectedCounts UInt16 with explicit effectiveAirI0 = 50000 (dark+flat ALREADY applied, NO flat file!)
    QTemporaryDir dirU16, dirTrans, dirLine, dirNoScale;
    ASSERT_TRUE(dirU16.isValid() && dirTrans.isValid() && dirLine.isValid() && dirNoScale.isValid());
    const double kAirI0 = 50000.0;

    auto makeIntensityObj = [](const QString &domain, const QString &pixType, int bits, double airI0) {
        QJsonObject intObj;
        intObj.insert(QStringLiteral("domain"), domain);
        intObj.insert(QStringLiteral("pixelType"), pixType);
        intObj.insert(QStringLiteral("storageContainer"), QStringLiteral("raw"));
        intObj.insert(QStringLiteral("endianness"), QStringLiteral("Little"));
        intObj.insert(QStringLiteral("headerBytes"), 0);
        intObj.insert(QStringLiteral("validBits"), bits);
        intObj.insert(QStringLiteral("appliedCorrections"),
                      QJsonObject{{QStringLiteral("offsetApplied"), true},
                                  {QStringLiteral("gainApplied"), true},
                                  {QStringLiteral("defectMapApplied"), true}});
        QJsonObject cs;
        cs.insert(QStringLiteral("effectiveAirI0"), airI0);
        cs.insert(QStringLiteral("zeroOffset"), 0.0);
        cs.insert(QStringLiteral("scaleSource"), QStringLiteral("CalibrationGainTarget"));
        intObj.insert(QStringLiteral("calibrationScale"), cs);
        return intObj;
    };

    SessionWriterHelper wU16{dirU16.path()}, wTrans{dirTrans.path()}, wLine{dirLine.path()}, wNoScale{dirNoScale.path()};
    auto base1 = buildCbctSessionJson(QStringLiteral("run_u16"), g, 36, 36, 360.0);
    base1.insert(QStringLiteral("intensity"), makeIntensityObj(QStringLiteral("CorrectedCounts"), QStringLiteral("UInt16"), 16, kAirI0));
    wU16.writeSessionJson(base1);

    auto base2 = buildCbctSessionJson(QStringLiteral("run_trans"), g, 36, 36, 360.0);
    base2.insert(QStringLiteral("intensity"), makeIntensityObj(QStringLiteral("NormalizedTransmission"), QStringLiteral("Float32"), 32, 0.0));
    wTrans.writeSessionJson(base2);

    auto base3 = buildCbctSessionJson(QStringLiteral("run_line"), g, 36, 36, 360.0);
    wLine.writeSessionJson(base3);

    auto base4 = buildCbctSessionJson(QStringLiteral("run_noscale"), g, 36, 36, 360.0);
    base4.insert(QStringLiteral("intensity"), makeIntensityObj(QStringLiteral("CorrectedCounts"), QStringLiteral("UInt16"), 16, 0.0));
    wNoScale.writeSessionJson(base4);

    for (int i = 0; i < 36; ++i) {
        std::vector<std::uint16_t> u16(frameN);
        std::vector<float> trans(frameN);
        std::vector<float> line(frameN);
        for (std::size_t p = 0; p < frameN; ++p) {
            const float att = simProj[static_cast<std::size_t>(i) * frameN + p];
            const double t = std::exp(-static_cast<double>(att));
            line[p] = att;
            trans[p] = static_cast<float>(t);
            u16[p] = static_cast<std::uint16_t>(std::clamp(std::llround(t * kAirI0), 1LL, 65535LL));
        }
        const QByteArray bU16(reinterpret_cast<const char *>(u16.data()), static_cast<int>(frameN * sizeof(std::uint16_t)));
        const QByteArray bTrans(reinterpret_cast<const char *>(trans.data()), static_cast<int>(frameN * sizeof(float)));
        const QByteArray bLine(reinterpret_cast<const char *>(line.data()), static_cast<int>(frameN * sizeof(float)));
        writeTypedProjection(wU16, i + 1, bU16, QStringLiteral("UInt16"), g.detCols, g.detRows, angles[static_cast<std::size_t>(i)]);
        writeTypedProjection(wTrans, i + 1, bTrans, QStringLiteral("Float32"), g.detCols, g.detRows, angles[static_cast<std::size_t>(i)]);
        writeTypedProjection(wLine, i + 1, bLine, QStringLiteral("Float32"), g.detCols, g.detRows, angles[static_cast<std::size_t>(i)]);
        writeTypedProjection(wNoScale, i + 1, bU16, QStringLiteral("UInt16"), g.detCols, g.detRows, angles[static_cast<std::size_t>(i)]);
    }
    wU16.writeFinalJson(QStringLiteral("Completed"), 36, true);
    wTrans.writeFinalJson(QStringLiteral("Completed"), 36, true);
    wLine.writeFinalJson(QStringLiteral("Completed"), 36, true);
    wNoScale.writeFinalJson(QStringLiteral("Completed"), 36, true);

    auto runSession = [&](const QString &dir, std::vector<float> *outVol) {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(dir, &err)) << err.toStdString();
        LeapIncrementalReconSession sess;
        IncrementalSessionOptions opts;
        ASSERT_TRUE(sess.open(src, roi, opts, &err)) << err.toStdString();
        const auto fin = sess.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        *outVol = extractFullVolume(sess);
    };

    std::vector<float> volU16, volTrans, volLine;
    runSession(dirU16.path(), &volU16);
    runSession(dirTrans.path(), &volTrans);
    runSession(dirLine.path(), &volLine);

    const CompareMetrics cmU16VsTrans = compareVolumes(volU16, volTrans);
    const CompareMetrics cmTransVsLine = compareVolumes(volTrans, volLine);
    EXPECT_LT(cmTransVsLine.relL2, 1e-4);
    EXPECT_LT(cmU16VsTrans.relL2, 5e-3) << "UInt16 CorrectedCounts vs Float32 NormalizedTransmission relL2=" << cmU16VsTrans.relL2;
    EXPECT_GT(cmU16VsTrans.pearson, 0.9999);

    // Missing scale for CorrectedCounts UInt16 MUST enter WaitingForCalibrationScale and NEVER guess I0 or publish!
    auto srcNoScale = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(srcNoScale->open(dirNoScale.path(), &err)) << err.toStdString();
    LeapIncrementalReconSession sessNoScale;
    IncrementalSessionOptions optsNoScale;
    ASSERT_TRUE(sessNoScale.open(srcNoScale, roi, optsNoScale, &err));
    EXPECT_EQ(sessNoScale.state(), SessionRunState::WaitingForCalibrationScale);
    EXPECT_TRUE(sessNoScale.pendingWork().missingCalibrationScale);
    const auto stWait = sessNoScale.stepIncremental();
    EXPECT_EQ(stWait.state, SessionRunState::WaitingForCalibrationScale);
    EXPECT_EQ(stWait.newlyProcessedViews, 0);
    const auto finWait = sessNoScale.finalizeAndVerify();
    EXPECT_FALSE(finWait.publishable);
    EXPECT_EQ(finWait.state, SessionRunState::WaitingForCalibrationScale);
}

TEST(CtReconStreaming, DeferredFullScanRarAndMarBlockPublishUntilStage2Completes) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 32;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 15.5;
    g.totalFrames = 36;
    g.projsPerTurn = 36;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -2.0, 2.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok);

    QTemporaryDir runDir, outPending, outFinal;
    ASSERT_TRUE(runDir.isValid() && outPending.isValid() && outFinal.isValid());
    SessionWriterHelper w{runDir.path()};
    w.writeSessionJson(buildCbctSessionJson(QStringLiteral("run_stage2_01"), g, 36, 36, 360.0));
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();
    for (int i = 0; i < 36; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        // Inject a synthetic bad column stripe for RAR to clean in Stage-2
        for (int r = 0; r < g.detRows; ++r) {
            f[static_cast<std::size_t>(r) * g.detCols + 25] += 0.12f;
        }
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
    }
    w.writeFinalJson(QStringLiteral("Completed"), 36, true);

    // 1) RAR + MAR enabled, executeDeferredStage2InFinalize = false -> MUST NOT publish!
    auto src1 = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(src1->open(runDir.path(), &err));
    IncrementalSessionOptions optsPending;
    optsPending.exportOpts.outputDir = outPending.path();
    optsPending.artifacts.ring.enabled = true;
    optsPending.artifacts.ring.method = RingRemovalMethod::ProjectionStripeMedian;
    optsPending.artifacts.ring.strength = 0.8;
    optsPending.artifacts.ring.radiusPx = 3;
    optsPending.artifacts.mar.enabled = true;
    optsPending.artifacts.mar.method = MetalArtifactMethod::FsMar;
    optsPending.executeDeferredStage2InFinalize = false;

    LeapIncrementalReconSession sPending;
    ASSERT_TRUE(sPending.open(src1, roi, optsPending, &err)) << err.toStdString();
    EXPECT_TRUE(sPending.pendingWork().requiresFullRecompute);
    const auto finPend = sPending.finalizeAndVerify();
    EXPECT_TRUE(finPend.ok);
    EXPECT_FALSE(finPend.publishable);
    EXPECT_FALSE(finPend.stage2Completed);
    EXPECT_EQ(finPend.state, SessionRunState::PendingRecompute);
    EXPECT_FALSE(QFileInfo::exists(outPending.filePath(QStringLiteral("recon_metadata.json"))));

    // 2) executeDeferredStage2InFinalize = true -> executes actual Stage-2 RAR + MAR and publishes UInt16!
    auto src2 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(src2->open(runDir.path(), &err));
    IncrementalSessionOptions optsExec = optsPending;
    optsExec.exportOpts.outputDir = outFinal.path();
    optsExec.exportOpts.bitDepth = OutputBitDepth::UInt16;
    optsExec.executeDeferredStage2InFinalize = true;

    LeapIncrementalReconSession sExec;
    ASSERT_TRUE(sExec.open(src2, roi, optsExec, &err)) << err.toStdString();
    const auto finExec = sExec.finalizeAndVerify();
    ASSERT_TRUE(finExec.ok && finExec.publishable) << finExec.errorText.toStdString();
    EXPECT_TRUE(finExec.stage2Completed);
    EXPECT_EQ(finExec.state, SessionRunState::Completed);
    EXPECT_GT(finExec.quantizationFloatMax, finExec.quantizationFloatMin);
    EXPECT_TRUE(QFileInfo::exists(finExec.metadataJsonPath));

    // Verify Stage-2 RAR+MAR actually changed the volume compared to uncorrected Stage-1 preview
    const CompareMetrics cmStage2Diff = compareVolumes(extractFullVolume(sExec), extractFullVolume(sPending));
    EXPECT_GT(cmStage2Diff.relL2, 0.02);

    // 3) Helical unsupported MAR must be rejected honestly as Unavailable (never publish!)
    const QString helFixDir = QStringLiteral(CTSTUDIO_SOURCE_DIR "/tests/fixtures/recon_session_v1/helical_minimal");
    auto helSrc = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(helSrc->open(helFixDir, &err)) << err.toStdString();
    IncrementalSessionOptions helBadOpts;
    helBadOpts.artifacts.mar.enabled = true;
    helBadOpts.artifacts.mar.method = MetalArtifactMethod::FsMar;
    HelicalIncrementalReconSession helBad;
    QString helErr;
    EXPECT_FALSE(helBad.open(helSrc, ReconRoiBox{-2, 2, -2, 2, 0, 10}, helBadOpts, &helErr));
    EXPECT_TRUE(helErr.contains(QStringLiteral("Unavailable")));
}

TEST(CtReconStreaming, RoiCoveragePixelMagChecksBAutoCorWithTxCropAndRecipePatch) {
    // 1) Base pixel pitch & declaredMagnification mismatch checks
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 80;
    g.detRows = 48;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 39.5;
    g.vCenterPx = 23.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;
    g.txOffset.enabled = true;
    g.txOffset.txCenterMm = 120.0;
    g.txOffset.txActualMm = 130.0; // tau = +10 mm
    g.txOffset.txSignToDetectorU = 1;
    g.offsetScan = true;

    QTemporaryDir badPixDir, badMagDir;
    ASSERT_TRUE(badPixDir.isValid() && badMagDir.isValid());
    QJsonObject objBadPix = buildCbctSessionJson(QStringLiteral("bad_pix"), g, 60, 60, 360.0);
    {
        QJsonObject gm = objBadPix.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("basePixelWidthMm"), 0.139); // 0.139 * binX(2) = 0.278 != 1.0!
        gm.insert(QStringLiteral("detector"), dm);
        objBadPix.insert(QStringLiteral("geometry"), gm);
    }
    writeBytesChecked(badPixDir.filePath(QStringLiteral("scan_session.json")),
                      QJsonDocument(objBadPix).toJson(QJsonDocument::Indented));
    CommittedStreamProjectionSource sBadPix;
    QString err;
    EXPECT_FALSE(sBadPix.open(badPixDir.path(), &err));
    EXPECT_TRUE(err.contains(QStringLiteral("basePixelWidthMm")));

    QJsonObject objBadMag = buildCbctSessionJson(QStringLiteral("bad_mag"), g, 60, 60, 360.0);
    {
        QJsonObject gm = objBadMag.value(QStringLiteral("geometry")).toObject();
        gm.insert(QStringLiteral("declaredMagnification"), 3.5); // SDD/SOD = 2.0 != 3.5!
        objBadMag.insert(QStringLiteral("geometry"), gm);
    }
    writeBytesChecked(badMagDir.filePath(QStringLiteral("scan_session.json")),
                      QJsonDocument(objBadMag).toJson(QJsonDocument::Indented));
    CommittedStreamProjectionSource sBadMag;
    EXPECT_FALSE(sBadMag.open(badMagDir.path(), &err));
    EXPECT_TRUE(err.contains(QStringLiteral("declaredMagnification")));

    // 2) ROI valid reconstruction coverage checks (TX overlap + Helical Tam-Danielsson truncation)
    const QString txFixDir = QStringLiteral(CTSTUDIO_SOURCE_DIR "/tests/fixtures/recon_session_v1/tx_offset_cbct_minimal");
    CommittedStreamProjectionSource txFixSrc;
    ASSERT_TRUE(txFixSrc.open(txFixDir, &err)) << err.toStdString();
    const RoiValidReconCoverage covTiny = computeRoiValidReconCoverage(txFixSrc.header());
    EXPECT_FALSE(covTiny.rotationAxisInsideRoi); // 8x8 tiny ROI cannot cover tau=25mm!
    EXPECT_FALSE(covTiny.warnings.isEmpty());

    // 3) B-side PendingAuto COR with ROI crop (8,4) + non-zero TX tau (+10 mm) + planted +1.25 px residual!
    const double plantedResidualPx = 1.25;
    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 17.0, 6.0, -4.0);
    ReconGeometry gSim = g;
    gSim.uCorPx = 39.5 + plantedResidualPx; // True projections shifted by +1.25 px residual + TX tau=+10mm!
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    QTemporaryDir corDir, corOut;
    ASSERT_TRUE(corDir.isValid() && corOut.isValid());
    SessionWriterHelper w{corDir.path()};
    // Session header has corInitMode = "PendingAuto", corResidualPx = 0.0, ROI crop (8, 4), TX tau = +10 mm!
    QJsonObject corSessObj = buildCbctSessionJson(QStringLiteral("run_autocor_tx"), g, 60, 60, 360.0,
                                                  false, /*roiX=*/8, /*roiY=*/4, /*corResidualPx=*/0.0);
    {
        QJsonObject gm = corSessObj.value(QStringLiteral("geometry")).toObject();
        gm.insert(QStringLiteral("declaredMagnification"), 2.0);
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("basePixelWidthMm"), 0.5);
        dm.insert(QStringLiteral("basePixelHeightMm"), 0.5);
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        corSessObj.insert(QStringLiteral("geometry"), gm);
        corSessObj.insert(QStringLiteral("recipeBinding"),
                          QJsonObject{{QStringLiteral("scanRecipeId"), QStringLiteral("scan_r1")},
                                      {QStringLiteral("reconRecipeId"), QStringLiteral("recon_r1")},
                                      {QStringLiteral("reconRecipeVersion"), 4}});
    }
    w.writeSessionJson(corSessObj);
    const QString origSessionSha = w.sessionSha256;

    auto srcCor = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcCor->open(corDir.path(), &err)) << err.toStdString();
    const RoiValidReconCoverage covTx = computeRoiValidReconCoverage(srcCor->header());
    EXPECT_TRUE(covTx.rotationAxisInsideRoi);
    EXPECT_GT(covTx.txOverlapMm, 10.0);
    EXPECT_GT(covTx.xyExtendedRadiusMm, covTx.xyValidRadiusMm + 5.0);

    IncrementalSessionOptions optsCor;
    optsCor.exportOpts.outputDir = corOut.path();
    optsCor.exportOpts.bitDepth = OutputBitDepth::UInt16;
    optsCor.autoCorSearchRangePx = 3.0;
    optsCor.autoCorFineStepPx = 0.25;

    LeapIncrementalReconSession sCor;
    ASSERT_TRUE(sCor.open(srcCor, roi, optsCor, &err)) << err.toStdString();
    EXPECT_EQ(sCor.state(), SessionRunState::WaitingForCor);

    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();
    // Send first 30 views (< 360 deg for TX offset) -> must remain WaitingForCor!
    for (int i = 0; i < 30; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto stEarly = sCor.stepIncremental();
    EXPECT_TRUE(stEarly.ok);
    EXPECT_EQ(stEarly.state, SessionRunState::WaitingForCor);
    EXPECT_EQ(stEarly.progress.corRecord.status, CorSolveStatus::WaitingForCoverage);

    // Send remaining views 31..60 -> B solves COR, locks residual near +1.25 px (NOT mixing principal point or TX!)
    for (int i = 30; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto stSolved = sCor.stepIncremental();
    ASSERT_TRUE(stSolved.ok) << stSolved.errorText.toStdString();
    EXPECT_EQ(stSolved.progress.corRecord.status, CorSolveStatus::SolvedLocked);
    EXPECT_NEAR(stSolved.progress.corRecord.solvedCorResidualPx, plantedResidualPx, 0.45)
        << "Solved residual=" << stSolved.progress.corRecord.solvedCorResidualPx
        << " note=" << stSolved.progress.corRecord.note.toStdString();

    w.writeFinalJson(QStringLiteral("Completed"), 60, true);
    const auto finCor = sCor.finalizeAndVerify();
    ASSERT_TRUE(finCor.ok && finCor.publishable) << finCor.errorText.toStdString();
    // Immutable scan_session.json was NEVER modified by B auto-COR!
    QFile sf(QDir(corDir.path()).filePath(QStringLiteral("scan_session.json")));
    ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
    EXPECT_EQ(sha256Hex(sf.readAll()), origSessionSha);

    // 4) ReconRecipePatch serialization & immutability guard
    ReconRecipePatch patch;
    patch.sourceRunId = srcCor->header().runId;
    patch.scanRecipeId = srcCor->header().recipeBinding.scanRecipeId;
    patch.reconRecipeId = srcCor->header().recipeBinding.reconRecipeId;
    patch.baseReconRecipeVersion = srcCor->header().recipeBinding.baseReconRecipeVersion;
    patch.filterKernel = FdkFilterKernel::SheppLogan;
    patch.artifacts.ring.enabled = true;
    patch.artifacts.ring.method = RingRemovalMethod::ProjectionStripeMedian;
    patch.artifacts.ring.strength = 0.6;
    patch.outputBitDepth = OutputBitDepth::UInt16;
    const QJsonObject patchJson = buildReconRecipePatchJson(patch);
    EXPECT_TRUE(validateReconRecipePatchJson(patchJson, &err)) << err.toStdString();
    EXPECT_EQ(patchJson.value(QStringLiteral("baseReconRecipeVersion")).toInt(), 4);

    // Attempting to smuggle acquisition geometry into changedParams must fail validation!
    QJsonObject badPatch = patchJson;
    QJsonObject ch = badPatch.value(QStringLiteral("changedParams")).toObject();
    ch.insert(QStringLiteral("sodMm"), 199.0);
    badPatch.insert(QStringLiteral("changedParams"), ch);
    EXPECT_FALSE(validateReconRecipePatchJson(badPatch, &err));
}

TEST(CtReconStreaming, AutoCorRejectsUnderRotatedGapDuplicateAndRecoversFromLowConfidence) {
    ReconGeometry gTx;
    gTx.modality = ReconModality::ConeBeam;
    gTx.sodMm = 200.0;
    gTx.sddMm = 400.0;
    gTx.detCols = 80;
    gTx.detRows = 48;
    gTx.pixelWidthMm = 1.0;
    gTx.pixelHeightMm = 1.0;
    gTx.voxelWidthMm = 0.5;
    gTx.voxelHeightMm = 0.5;
    gTx.uCorPx = 39.5;
    gTx.vCenterPx = 23.5;
    gTx.totalFrames = 60;
    gTx.projsPerTurn = 60;
    gTx.angularSpanDeg = 360.0;
    gTx.txOffset.enabled = true;
    gTx.txOffset.txCenterMm = 120.0;
    gTx.txOffset.txActualMm = 130.0;
    gTx.txOffset.txSignToDetectorU = 1;
    gTx.offsetScan = true;

    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = roi.nx(gTx.voxelWidthMm), ny = roi.ny(gTx.voxelWidthMm), nz = roi.nz(gTx.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              gTx.voxelWidthMm, gTx.voxelHeightMm, 17.0, 6.0, -4.0);
    LeapReconBackend leap;
    const std::size_t frameN = static_cast<std::size_t>(gTx.detRows) * gTx.detCols;

    auto runNegativeTxCase = [&](const QString &runTag, const std::vector<double> &badAngles,
                                 const QString &expectedDiagSubstr) {
        ReconGeometry gSim = gTx;
        gSim.anglesDeg = badAngles;
        const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::Balanced);
        ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

        QTemporaryDir d, outD;
        ASSERT_TRUE(d.isValid() && outD.isValid());
        SessionWriterHelper w{d.path()};
        QJsonObject sess = buildCbctSessionJson(runTag, gTx, 60, 60, 360.0);
        {
            QJsonObject gm = sess.value(QStringLiteral("geometry")).toObject();
            QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
            dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
            gm.insert(QStringLiteral("detector"), dm);
            sess.insert(QStringLiteral("geometry"), gm);
            sess.insert(QStringLiteral("validationPolicy"),
                        QJsonObject{{QStringLiteral("maxAllowedAngularGapDeg"), 18.0}});
        }
        w.writeSessionJson(sess);
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, gTx.detCols, gTx.detRows, badAngles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, 130.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);

        auto src = std::make_shared<CommittedStreamProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(d.path(), &err)) << err.toStdString();
        IncrementalSessionOptions opts;
        opts.exportOpts.outputDir = outD.path();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
        const auto st = s.stepIncremental();
        EXPECT_TRUE(st.ok);
        EXPECT_NE(st.progress.corRecord.status, CorSolveStatus::SolvedLocked) << runTag.toStdString();
        const auto fin = s.finalizeAndVerify();
        EXPECT_FALSE(fin.publishable) << runTag.toStdString();
        EXPECT_EQ(fin.exportedSlices, 0) << runTag.toStdString();
        EXPECT_EQ(fin.state, SessionRunState::WaitingForCor) << runTag.toStdString();
        if (!expectedDiagSubstr.isEmpty()) {
            EXPECT_TRUE(fin.progress.corRecord.note.contains(expectedDiagSubstr, Qt::CaseInsensitive))
                << "note=" << fin.progress.corRecord.note.toStdString();
        }
    };

    // 1) Negative: TX frame count reaches 60/60 planned, but total rotation is only 270 deg -> MUST NOT lock or publish!
    std::vector<double> under270(60);
    for (int i = 0; i < 60; ++i) under270[static_cast<std::size_t>(i)] = static_cast<double>(i) * 4.5;
    runNegativeTxCase(QStringLiteral("tx_under_270"), under270, QStringLiteral("Waiting for measured COR"));

    // 2) Negative: TX with a 48-degree interior gap in the middle -> MUST NOT lock or publish!
    std::vector<double> gapped(60);
    for (int i = 0; i < 30; ++i) gapped[static_cast<std::size_t>(i)] = static_cast<double>(i) * 5.0;
    for (int i = 30; i < 60; ++i) gapped[static_cast<std::size_t>(i)] = 195.0 + static_cast<double>(i - 30) * 5.5;
    runNegativeTxCase(QStringLiteral("tx_interior_gap"), gapped, QStringLiteral("gap"));

    // 3) Negative: Abnormal repeated/stuck angle -> MUST NOT lock or publish!
    std::vector<double> dupAngle(60);
    for (int i = 0; i < 60; ++i) dupAngle[static_cast<std::size_t>(i)] = static_cast<double>(i) * 6.0;
    dupAngle[25] = dupAngle[24];
    runNegativeTxCase(QStringLiteral("tx_dup_angle"), dupAngle, QStringLiteral("repeated"));

    // 4) Recovery: Circular CBCT fails with FailedLowConfidence at early 180+fan (due to zero/shutter-closed early views),
    //    then recovers cleanly once remaining valid views arrive and locks planted +1.0 px residual!
    ReconGeometry gCirc = gTx;
    gCirc.txOffset.enabled = false;
    gCirc.txOffset.txActualMm = 120.0;
    gCirc.offsetScan = false;
    ReconGeometry gCircSim = gCirc;
    const double plantedCircRes = 1.0;
    gCircSim.uCorPx = 39.5 + plantedCircRes;
    const ForwardProjectResult fpCirc = leap.forwardProjectVolume(gCircSim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fpCirc.ok) << fpCirc.errorText.toStdString();

    QTemporaryDir recDir, recOut;
    ASSERT_TRUE(recDir.isValid() && recOut.isValid());
    SessionWriterHelper wRec{recDir.path()};
    QJsonObject recSess = buildCbctSessionJson(QStringLiteral("circ_cor_recover"), gCirc, 60, 60, 360.0);
    {
        QJsonObject gm = recSess.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        recSess.insert(QStringLiteral("geometry"), gm);
        // Set minCorPeakGain so early ~216-deg short-scan (36 views, low conjugate overlap) triggers FailedLowConfidence,
        // while full 360-deg (60 views, full conjugate overlap) exceeds the threshold and recovers!
        recSess.insert(QStringLiteral("validationPolicy"),
                       QJsonObject{{QStringLiteral("minCorPeakGain"), 0.01}});
    }
    wRec.writeSessionJson(recSess);

    auto srcRec = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(srcRec->open(recDir.path(), &err)) << err.toStdString();
    IncrementalSessionOptions recOpts;
    recOpts.exportOpts.outputDir = recOut.path();
    recOpts.autoCorSearchRangePx = 3.0;
    recOpts.autoCorFineStepPx = 0.25;
    LeapIncrementalReconSession sRec;
    ASSERT_TRUE(sRec.open(srcRec, roi, recOpts, &err)) << err.toStdString();

    // Feed views 1..36 (216 deg >= 180+fan): inject near-blank signal on views 1..36? No—use realistic early views
    // by first checking early 36 views with an intentionally high gain threshold or blank early views?
    // Even cleaner: feed blank (zero) frames for views 1..36 on a separate verification, OR use a separate test
    // where views 1..36 have flat constant attenuation (zero contrast -> guaranteed FailedLowConfidence at view 36),
    // followed by real phantom views 37..60 -> re-evaluates at view 60 and recovers!
    const std::vector<double> circAngles = gCirc.effectiveAnglesDeg();
    // Views 1..36: very weak/noisy signal (0.02x) so early short-scan fails confidence; views 37..60: full signal
    // Actually: zero contrast on views 1..36 guarantees bestFineScore == 0 -> FailedLowConfidence at view 36,
    // and then views 37..60 carry real phantom signal spanning 144 deg; wait—let's make views 1..36 scaled 0.001f + noise
    // or flat 0.0f? With flat 0.0f on 1..36 and real projections on 37..60, COR still converges cleanly because 37..60
    // spans 144 deg — even better, check with 1..35 flat? No, 144 deg has less conjugate overlap; better:
    // keep ALL 60 views as real projections, but set minCorPeakGain dynamically? No, scan_session.json is immutable!
    // What happens on real projections at 36 views vs 60 views? At 36 views (210 deg), views 1..36 have 180+30 deg
    // overlap, so peakGain(36) < peakGain(60). Let's feed 36 views with 0.0f ONLY if we want guaranteed failure,
    // OR even cleaner: feed views 1..36 with 100% real projections for a second check, and feed views 1..36 with
    // zeroed projections ONLY for views 1..15? Wait: at view 36 we need FailedLowConfidence!
    // Let's measure peakGain(36) vs peakGain(60) directly using real projections on the first 36 views vs 60 views:
    // Actually: if views 1..36 are flat 0.0f and we have 120 planned views (so 37..120 = 84 views = 252 deg of real
    // projections!), then at view 70 (210 deg, all flat 0.0f) -> GUARANTEED FailedLowConfidence (score == 0),
    // and then views 71..120 + ... wait: if views 1..36 are flat 0.0f out of 120 views (3 deg/view), 36 views is 108 deg;
    // at 72 views (216 deg), 36 views are flat and 36 are real; if views 1..72 are flat and 73..180 are real?
    // Even simpler: use 90 views over 540 deg (1.5 turns, 6 deg/view)!
    //   - Views 1..36 (0..210 deg): flat 0.0f (e.g., X-ray source shutter closed / dark warm-up) -> GUARANTEED FailedLowConfidence!
    //   - Views 37..90 (216..534 deg, full 324+ deg of real phantom projections!): B re-evaluates and RECOVERS -> SolvedLocked!
    QTemporaryDir recDir2, recOut2;
    ASSERT_TRUE(recDir2.isValid() && recOut2.isValid());
    ReconGeometry gRec = gCirc;
    gRec.totalFrames = 96;
    gRec.projsPerTurn = 60;
    gRec.angularSpanDeg = 576.0;
    ReconGeometry gRecSim = gRec;
    gRecSim.uCorPx = 39.5 + plantedCircRes;
    const ForwardProjectResult fpRec = leap.forwardProjectVolume(gRecSim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fpRec.ok) << fpRec.errorText.toStdString();

    SessionWriterHelper wRec2{recDir2.path()};
    QJsonObject recSess2 = buildCbctSessionJson(QStringLiteral("circ_cor_recover_96"), gRec, 96, 60, 576.0);
    {
        QJsonObject gm = recSess2.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        recSess2.insert(QStringLiteral("geometry"), gm);
    }
    wRec2.writeSessionJson(recSess2);

    auto srcRec2 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcRec2->open(recDir2.path(), &err)) << err.toStdString();
    IncrementalSessionOptions recOpts2;
    recOpts2.exportOpts.outputDir = recOut2.path();
    recOpts2.autoCorSearchRangePx = 3.0;
    recOpts2.autoCorFineStepPx = 0.25;
    LeapIncrementalReconSession sRec2;
    ASSERT_TRUE(sRec2.open(srcRec2, roi, recOpts2, &err)) << err.toStdString();

    const std::vector<double> recAngles = gRec.effectiveAnglesDeg();
    const std::vector<float> flatZero(frameN, 0.0f);
    // First 36 views (216 deg >= 180+fan): zero contrast -> must enter FailedLowConfidence (NOT SolvedLocked!)
    for (int i = 0; i < 36; ++i) {
        wRec2.appendProjectionFloat32Raw(i + 1, flatZero, gRec.detCols, gRec.detRows,
                                         recAngles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    const auto stFail = sRec2.stepIncremental();
    EXPECT_TRUE(stFail.ok);
    EXPECT_EQ(stFail.progress.corRecord.status, CorSolveStatus::FailedLowConfidence);
    EXPECT_EQ(stFail.state, SessionRunState::WaitingForCor);

    // Remaining 60 views (360 full degrees of real phantom projections): must NOT deadlock; re-evaluates & locks!
    for (int i = 36; i < 96; ++i) {
        std::vector<float> f(fpRec.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fpRec.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wRec2.appendProjectionFloat32Raw(i + 1, f, gRec.detCols, gRec.detRows,
                                         recAngles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    const auto stRecover = sRec2.stepIncremental();
    ASSERT_TRUE(stRecover.ok) << stRecover.errorText.toStdString();
    EXPECT_EQ(stRecover.progress.corRecord.status, CorSolveStatus::SolvedLocked);
    EXPECT_NEAR(stRecover.progress.corRecord.solvedCorResidualPx, plantedCircRes, 0.45);
    wRec2.writeFinalJson(QStringLiteral("Completed"), 96, true);
    const auto finRec = sRec2.finalizeAndVerify();
    ASSERT_TRUE(finRec.ok && finRec.publishable) << finRec.errorText.toStdString();
}

TEST(CtReconStreaming, AutoCorAndStage2MemoryPrecheckProbeRowAndSlabBounds) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 80;
    g.detRows = 64; // Full 60x64x80 float stack = 1,228,800 B (~1.17 MiB); probe-row slab is ~5x smaller!
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 39.5;
    g.vCenterPx = 31.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-18.0, 18.0, -18.0, 18.0, -2.0, 2.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 14.0, 6.0, -4.0);
    ReconGeometry gSim = g;
    gSim.uCorPx = 39.5 + 1.0;
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::uint64_t fullProjStackBytes = static_cast<std::uint64_t>(g.totalFrames) * frameN * sizeof(float);
    const std::vector<double> angles = g.effectiveAnglesDeg();

    QTemporaryDir runDir;
    ASSERT_TRUE(runDir.isValid());
    SessionWriterHelper w{runDir.path()};
    QJsonObject sess = buildCbctSessionJson(QStringLiteral("run_mem_guard"), g, 60, 60, 360.0);
    {
        QJsonObject gm = sess.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        sess.insert(QStringLiteral("geometry"), gm);
    }
    w.writeSessionJson(sess);
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    w.writeFinalJson(QStringLiteral("Completed"), 60, true);

    auto src = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(src->open(runDir.path(), &err)) << err.toStdString();

    // 1) Auto-COR with budget STRICTLY LESS than full-detector projStack succeeds via probe-row reading!
    QTemporaryDir outCorOk;
    ASSERT_TRUE(outCorOk.isValid());
    IncrementalSessionOptions optsCorOk;
    optsCorOk.exportOpts.outputDir = outCorOk.path();
    optsCorOk.maxAutoCorMemoryBytesOverride = (fullProjStackBytes * 60ULL) / 100ULL; // 60% of full stack!
    optsCorOk.autoCorSearchRangePx = 3.0;
    optsCorOk.autoCorFineStepPx = 0.25;
    LeapIncrementalReconSession sCorOk;
    ASSERT_TRUE(sCorOk.open(src, roi, optsCorOk, &err)) << err.toStdString();
    const auto stCorOk = sCorOk.stepIncremental();
    ASSERT_TRUE(stCorOk.ok) << stCorOk.errorText.toStdString();
    EXPECT_EQ(stCorOk.progress.corRecord.status, CorSolveStatus::SolvedLocked);
    EXPECT_NEAR(stCorOk.progress.corRecord.solvedCorResidualPx, 1.0, 0.45);

    // 2) Auto-COR with ultra-tight budget triggers diagnosable MemoryInsufficient, blocks publish, preserves projections!
    QTemporaryDir outCorOom;
    ASSERT_TRUE(outCorOom.isValid());
    IncrementalSessionOptions optsCorOom = optsCorOk;
    optsCorOom.exportOpts.outputDir = outCorOom.path();
    optsCorOom.maxAutoCorMemoryBytesOverride = 64ULL * 1024ULL; // 64 KiB -> guaranteed pre-check halt
    LeapIncrementalReconSession sCorOom;
    ASSERT_TRUE(sCorOom.open(src, roi, optsCorOom, &err)) << err.toStdString();
    const auto stCorOom = sCorOom.stepIncremental();
    EXPECT_TRUE(stCorOom.ok);
    EXPECT_EQ(stCorOom.state, SessionRunState::MemoryInsufficient);
    EXPECT_TRUE(stCorOom.pendingWork.memoryInsufficient);
    EXPECT_GT(stCorOom.pendingWork.requiredMemoryBytes, stCorOom.pendingWork.budgetMemoryBytes);
    const auto finCorOom = sCorOom.finalizeAndVerify();
    EXPECT_TRUE(finCorOom.ok);
    EXPECT_FALSE(finCorOom.publishable);
    EXPECT_EQ(finCorOom.state, SessionRunState::MemoryInsufficient);
    EXPECT_EQ(finCorOom.exportedSlices, 0);
    // Archived projections on disk remain 100% intact!
    EXPECT_TRUE(src->verifyFinalManifestIntegrity(true).publishable);

    // 3) Stage-2 RAR (projection-domain) succeeds via slab-row reading under budget < full-detector stack!
    QTemporaryDir outS2Ok, outS2Oom, outMarOom;
    ASSERT_TRUE(outS2Ok.isValid() && outS2Oom.isValid() && outMarOom.isValid());
    QTemporaryDir runLockedDir;
    ASSERT_TRUE(runLockedDir.isValid());
    SessionWriterHelper wL{runLockedDir.path()};
    wL.writeSessionJson(buildCbctSessionJson(QStringLiteral("run_mem_s2"), gSim, 60, 60, 360.0));
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wL.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    wL.writeFinalJson(QStringLiteral("Completed"), 60, true);
    auto srcL = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcL->open(runLockedDir.path(), &err)) << err.toStdString();

    IncrementalSessionOptions optsS2Ok;
    optsS2Ok.exportOpts.outputDir = outS2Ok.path();
    optsS2Ok.artifacts.ring.enabled = true;
    optsS2Ok.artifacts.ring.method = RingRemovalMethod::ProjectionStripeMedian;
    optsS2Ok.maxStage2MemoryBytesOverride = (fullProjStackBytes * 75ULL) / 100ULL; // < full stack!
    LeapIncrementalReconSession sS2Ok;
    ASSERT_TRUE(sS2Ok.open(srcL, roi, optsS2Ok, &err)) << err.toStdString();
    const auto finS2Ok = sS2Ok.finalizeAndVerify();
    ASSERT_TRUE(finS2Ok.ok && finS2Ok.publishable && finS2Ok.stage2Completed) << finS2Ok.errorText.toStdString();

    // 4) Stage-2 RAR under ultra-tight memory budget -> diagnosable MemoryInsufficient, 0 slices, projections preserved!
    IncrementalSessionOptions optsS2Oom = optsS2Ok;
    optsS2Oom.exportOpts.outputDir = outS2Oom.path();
    optsS2Oom.maxStage2MemoryBytesOverride = 64ULL * 1024ULL;
    LeapIncrementalReconSession sS2Oom;
    ASSERT_TRUE(sS2Oom.open(srcL, roi, optsS2Oom, &err)) << err.toStdString();
    const auto finS2Oom = sS2Oom.finalizeAndVerify();
    EXPECT_TRUE(finS2Oom.ok);
    EXPECT_FALSE(finS2Oom.publishable);
    EXPECT_EQ(finS2Oom.state, SessionRunState::MemoryInsufficient);
    EXPECT_TRUE(finS2Oom.pendingWork.memoryInsufficient);
    EXPECT_EQ(finS2Oom.exportedSlices, 0);
    EXPECT_TRUE(srcL->verifyFinalManifestIntegrity(true).publishable);

    // 5) Stage-2 volumetric FS-MAR under budget < full volumetric stack -> MemoryInsufficient, 0 slices, preserved!
    IncrementalSessionOptions optsMarOom;
    optsMarOom.exportOpts.outputDir = outMarOom.path();
    optsMarOom.artifacts.mar.enabled = true;
    optsMarOom.artifacts.mar.method = MetalArtifactMethod::FsMar;
    optsMarOom.maxStage2MemoryBytesOverride = (fullProjStackBytes * 75ULL) / 100ULL;
    LeapIncrementalReconSession sMarOom;
    ASSERT_TRUE(sMarOom.open(srcL, roi, optsMarOom, &err)) << err.toStdString();
    const auto finMarOom = sMarOom.finalizeAndVerify();
    EXPECT_TRUE(finMarOom.ok);
    EXPECT_FALSE(finMarOom.publishable);
    EXPECT_EQ(finMarOom.state, SessionRunState::MemoryInsufficient);
    EXPECT_TRUE(finMarOom.pendingWork.memoryInsufficient);
    EXPECT_EQ(finMarOom.exportedSlices, 0);
    EXPECT_TRUE(srcL->verifyFinalManifestIntegrity(true).publishable);
}

TEST(CtReconStreaming, ProvisionalPreviewHistoricalMatchRoiChangeMismatchReplayAndLowConfidence) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 80;
    g.detRows = 48;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 39.5;
    g.vCenterPx = 23.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;
    g.txOffset.enabled = true;
    g.txOffset.txCenterMm = 120.0;
    g.txOffset.txActualMm = 130.0; // Single-turn TX tau = +10 mm
    g.txOffset.txSignToDetectorU = 1;
    g.offsetScan = true;

    const double plantedResidualPx = 1.25;
    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -2.5, 2.5};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 17.0, 6.0, -4.0);
    ReconGeometry gSim = g;
    gSim.uCorPx = 39.5 + plantedResidualPx;
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto makeTxPendingAutoSessionObj = [&](const QString &runId, int roiX, int roiY, double minPeakGain) {
        QJsonObject obj = buildCbctSessionJson(runId, g, 60, 60, 360.0, false, roiX, roiY, 0.0);
        QJsonObject gm = obj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        obj.insert(QStringLiteral("geometry"), gm);
        if (minPeakGain > 0.0) {
            obj.insert(QStringLiteral("validationPolicy"),
                       QJsonObject{{QStringLiteral("minCorPeakGain"), minPeakGain}});
        }
        return obj;
    };

    // -------------------------------------------------------------------------
    // 1) First scan WITHOUT history (NominalGeometrySeed):
    //    Single-turn TX produces immediate provisional preview at view 30 (<360 deg),
    //    forbids publish before confirmation, then replays from view 1 on mismatch!
    // -------------------------------------------------------------------------
    QTemporaryDir dir1, out1;
    ASSERT_TRUE(dir1.isValid() && out1.isValid());
    SessionWriterHelper w1{dir1.path()};
    w1.writeSessionJson(makeTxPendingAutoSessionObj(QStringLiteral("tx_first_no_hist"), 8, 4, 0.0));
    const QString origSha1 = w1.sessionSha256;

    auto src1 = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(src1->open(dir1.path(), &err)) << err.toStdString();
    IncrementalSessionOptions opts1;
    opts1.exportOpts.outputDir = out1.path();
    opts1.autoCorSearchRangePx = 3.0;
    opts1.autoCorFineStepPx = 0.25;
    opts1.corReuseTolerancePx = 0.20;
    LeapIncrementalReconSession s1;
    ASSERT_TRUE(s1.open(src1, roi, opts1, &err)) << err.toStdString();

    for (int i = 0; i < 30; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w1.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto st1Mid = s1.stepIncremental();
    ASSERT_TRUE(st1Mid.ok);
    EXPECT_EQ(st1Mid.state, SessionRunState::WaitingForCor);
    EXPECT_EQ(st1Mid.progress.corRecord.centerSource, CorCenterSource::NominalGeometrySeed);
    EXPECT_EQ(st1Mid.progress.reusableOfficialViewsCommitted, 0);
    EXPECT_GT(st1Mid.progress.processedUpToIndex, 0);
    const auto pv1Mid = s1.getPreviewSlice(0.0);
    EXPECT_TRUE(pv1Mid.ok);
    EXPECT_TRUE(pv1Mid.isProvisional);
    EXPECT_FALSE(pv1Mid.isFinalOfficial);
    EXPECT_EQ(pv1Mid.corCenterSource, CorCenterSource::NominalGeometrySeed);
    EXPECT_EQ(pv1Mid.accumulatedViews, 29);
    EXPECT_NEAR(pv1Mid.activeUCorPx, 39.5, 1e-4);

    // Remaining views 31..60 -> auto-COR detects mismatch (+1.25 vs 0.0), discards provisional & replays from view 1!
    for (int i = 30; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w1.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto st1Done = s1.stepIncremental();
    ASSERT_TRUE(st1Done.ok) << st1Done.errorText.toStdString();
    EXPECT_EQ(st1Done.progress.corRecord.status, CorSolveStatus::SolvedLocked);
    EXPECT_EQ(st1Done.progress.corRecord.centerSource, CorCenterSource::CurrentScanAutoConfirmed);
    EXPECT_TRUE(st1Done.progress.corRecord.replayTriggered);
    EXPECT_FALSE(st1Done.progress.corRecord.reusedProvisionalAccumulation);
    w1.writeFinalJson(QStringLiteral("Completed"), 60, true);
    const auto fin1 = s1.finalizeAndVerify();
    ASSERT_TRUE(fin1.ok && fin1.publishable) << fin1.errorText.toStdString();
    EXPECT_TRUE(fin1.confirmedHistoricalCor.valid);
    EXPECT_EQ(fin1.confirmedHistoricalCor.sourceRoiX, 8);

    // Offline parity check with same solved COR (zero mixing of nominal 0.0 views!)
    ReconGeometry gRef1 = g;
    gRef1.uCorPx = 39.5 + fin1.progress.corRecord.solvedCorResidualPx;
    std::vector<float> offVol1;
    ASSERT_TRUE(leap.reconstructVolumeFromProjections(gRef1, roi, fp.projections, HardwareProfile::Balanced, &offVol1));
    std::vector<float> onMid1;
    ASSERT_TRUE(s1.copySliceFloat32(nz / 2, &onMid1));
    std::vector<float> offMid1(offVol1.begin() + static_cast<std::size_t>(nz / 2) * nx * ny,
                               offVol1.begin() + static_cast<std::size_t>(nz / 2 + 1) * nx * ny);
    const CompareMetrics cm1 = compareVolumes(onMid1, offMid1);
    EXPECT_LT(cm1.relL2, 0.02) << "relL2=" << cm1.relL2;
    EXPECT_GT(cm1.pearson, 0.999);
    // Original scan_session.json never altered by provisional preview or COR solve!
    QFile f1Check(QDir(dir1.path()).filePath(QStringLiteral("scan_session.json")));
    ASSERT_TRUE(f1Check.open(QIODevice::ReadOnly));
    EXPECT_EQ(sha256Hex(f1Check.readAll()), origSha1);

    // -------------------------------------------------------------------------
    // 2) Second scan WITH matched verified history -> immediate preview + DIRECT REUSE!
    // -------------------------------------------------------------------------
    QTemporaryDir dir2, out2;
    ASSERT_TRUE(dir2.isValid() && out2.isValid());
    SessionWriterHelper w2{dir2.path()};
    w2.writeSessionJson(makeTxPendingAutoSessionObj(QStringLiteral("tx_matched_hist"), 8, 4, 0.0));
    auto src2 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(src2->open(dir2.path(), &err)) << err.toStdString();
    IncrementalSessionOptions opts2 = opts1;
    opts2.exportOpts.outputDir = out2.path();
    opts2.historicalCorRecords = {fin1.confirmedHistoricalCor};
    LeapIncrementalReconSession s2;
    ASSERT_TRUE(s2.open(src2, roi, opts2, &err)) << err.toStdString();

    for (int i = 0; i < 30; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w2.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto st2Mid = s2.stepIncremental();
    ASSERT_TRUE(st2Mid.ok);
    const auto pv2Mid = s2.getPreviewSlice(0.0);
    EXPECT_TRUE(pv2Mid.ok && pv2Mid.isProvisional && !pv2Mid.isFinalOfficial);
    EXPECT_EQ(pv2Mid.corCenterSource, CorCenterSource::HistoricalVerifiedSeed);
    EXPECT_NEAR(pv2Mid.activeCorResidualPx, fin1.progress.corRecord.solvedCorResidualPx, 1e-4);

    for (int i = 30; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w2.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto st2Done = s2.stepIncremental();
    ASSERT_TRUE(st2Done.ok);
    EXPECT_EQ(st2Done.progress.corRecord.status, CorSolveStatus::SolvedLocked);
    EXPECT_TRUE(st2Done.progress.corRecord.reusedProvisionalAccumulation);
    EXPECT_FALSE(st2Done.progress.corRecord.replayTriggered);
    EXPECT_GT(st2Done.progress.reusableOfficialViewsCommitted, 0);
    w2.writeFinalJson(QStringLiteral("Completed"), 60, true);
    const auto fin2 = s2.finalizeAndVerify();
    ASSERT_TRUE(fin2.ok && fin2.publishable && fin2.reusedIncrementalWork);

    // -------------------------------------------------------------------------
    // 3) ROI Change (roiX: 8 -> 20): MUST recompute cropped principal point, NOT reuse old local ROI center!
    // -------------------------------------------------------------------------
    QTemporaryDir dir3, out3;
    ASSERT_TRUE(dir3.isValid() && out3.isValid());
    ReconGeometry gRoi3 = g;
    gRoi3.uCorPx = 31.5; // Shifted principalPointOutputX after different ROI crop!
    ReconGeometry gRoi3Sim = gRoi3;
    gRoi3Sim.uCorPx = 31.5 + plantedResidualPx;
    const ForwardProjectResult fp3 = leap.forwardProjectVolume(gRoi3Sim, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp3.ok);
    SessionWriterHelper w3{dir3.path()};
    QJsonObject obj3 = buildCbctSessionJson(QStringLiteral("tx_roi_changed"), gRoi3, 60, 60, 360.0, false, 20, 4, 0.0);
    {
        QJsonObject gm = obj3.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
        gm.insert(QStringLiteral("detector"), dm);
        obj3.insert(QStringLiteral("geometry"), gm);
    }
    w3.writeSessionJson(obj3);
    auto src3 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(src3->open(dir3.path(), &err)) << err.toStdString();
    IncrementalSessionOptions opts3 = opts2;
    opts3.exportOpts.outputDir = out3.path();
    LeapIncrementalReconSession s3;
    ASSERT_TRUE(s3.open(src3, roi, opts3, &err)) << err.toStdString();
    for (int i = 0; i < 30; ++i) {
        std::vector<float> f(fp3.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp3.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w3.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    ASSERT_TRUE(s3.stepIncremental().ok);
    const auto pv3Mid = s3.getPreviewSlice(0.0);
    EXPECT_TRUE(pv3Mid.ok && pv3Mid.isProvisional);
    EXPECT_EQ(pv3Mid.corCenterSource, CorCenterSource::HistoricalVerifiedSeed);
    // Active uCor MUST be recomputed around new principalPointOutputX=31.5 (~32.75), NOT old 39.5+1.25=40.75!
    EXPECT_NEAR(pv3Mid.activeUCorPx, 31.5 + fin1.progress.corRecord.solvedCorResidualPx, 1e-4);

    // -------------------------------------------------------------------------
    // 4) Stale/Mismatched Historical COR (-1.5 px vs true +1.25 px) -> Discard & Replay, ZERO mixing!
    // -------------------------------------------------------------------------
    QTemporaryDir dir4, out4;
    ASSERT_TRUE(dir4.isValid() && out4.isValid());
    SessionWriterHelper w4{dir4.path()};
    w4.writeSessionJson(makeTxPendingAutoSessionObj(QStringLiteral("tx_hist_mismatch"), 8, 4, 0.0));
    auto src4 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(src4->open(dir4.path(), &err)) << err.toStdString();
    VerifiedHistoricalCorRecord staleHist = fin1.confirmedHistoricalCor;
    staleHist.verifiedCorResidualMm = -1.5 * g.pixelWidthMm;
    IncrementalSessionOptions opts4 = opts1;
    opts4.exportOpts.outputDir = out4.path();
    opts4.historicalCorRecords = {staleHist};
    LeapIncrementalReconSession s4;
    ASSERT_TRUE(s4.open(src4, roi, opts4, &err)) << err.toStdString();
    for (int i = 0; i < 30; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w4.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    ASSERT_TRUE(s4.stepIncremental().ok);
    for (int i = 30; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w4.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    const auto st4Done = s4.stepIncremental();
    ASSERT_TRUE(st4Done.ok);
    EXPECT_TRUE(st4Done.progress.corRecord.replayTriggered);
    EXPECT_FALSE(st4Done.progress.corRecord.reusedProvisionalAccumulation);
    w4.writeFinalJson(QStringLiteral("Completed"), 60, true);
    const auto fin4 = s4.finalizeAndVerify();
    ASSERT_TRUE(fin4.ok && fin4.publishable);
    std::vector<float> onMid4;
    ASSERT_TRUE(s4.copySliceFloat32(nz / 2, &onMid4));
    const CompareMetrics cm4 = compareVolumes(onMid4, offMid1);
    EXPECT_LT(cm4.relL2, 0.02) << "Mismatch replay must have zero mixing! relL2=" << cm4.relL2;

    // -------------------------------------------------------------------------
    // 5) Low-Confidence Auto-COR with matched history: MUST NOT promote history to official or publish!
    // -------------------------------------------------------------------------
    QTemporaryDir dir5, out5;
    ASSERT_TRUE(dir5.isValid() && out5.isValid());
    SessionWriterHelper w5{dir5.path()};
    w5.writeSessionJson(makeTxPendingAutoSessionObj(QStringLiteral("tx_hist_low_conf"), 8, 4, 0.99));
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w5.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    w5.writeFinalJson(QStringLiteral("Completed"), 60, true);
    auto src5 = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(src5->open(dir5.path(), &err)) << err.toStdString();
    IncrementalSessionOptions opts5 = opts2;
    opts5.exportOpts.outputDir = out5.path();
    LeapIncrementalReconSession s5;
    ASSERT_TRUE(s5.open(src5, roi, opts5, &err)) << err.toStdString();
    const auto st5 = s5.stepIncremental();
    EXPECT_TRUE(st5.ok);
    EXPECT_EQ(st5.progress.corRecord.status, CorSolveStatus::FailedLowConfidence);
    EXPECT_EQ(st5.progress.corRecord.centerSource, CorCenterSource::HistoricalVerifiedSeed);
    const auto fin5 = s5.finalizeAndVerify();
    EXPECT_TRUE(fin5.ok);
    EXPECT_FALSE(fin5.publishable);
    EXPECT_EQ(fin5.exportedSlices, 0);
    EXPECT_FALSE(fin5.confirmedHistoricalCor.valid);
}

TEST(CtReconStreaming, OnlinePriorityPreemptionMultiPauseCrashRecoveryAndNonInterruptible) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 40;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 19.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -1.5, 1.5};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto writeCompleteDataset = [&](const QString &dirPath, const QString &runId) {
        SessionWriterHelper w{dirPath};
        w.writeSessionJson(buildCbctSessionJson(runId, g, 60, 60, 360.0));
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);
    };

    // Baseline uninterrupted run
    QTemporaryDir dirA, dirB, outBase, outA, outB;
    ASSERT_TRUE(dirA.isValid() && dirB.isValid() && outBase.isValid() && outA.isValid() && outB.isValid());
    writeCompleteDataset(dirA.path(), QStringLiteral("offline_job_A"));
    writeCompleteDataset(dirB.path(), QStringLiteral("online_job_B"));

    auto srcBase = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(srcBase->open(dirA.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsBase;
    optsBase.exportOpts.outputDir = outBase.path();
    optsBase.taskId = QStringLiteral("baseline_A");
    optsBase.maxViewsPerIncrementalUnit = 15;
    LeapIncrementalReconSession sBase;
    ASSERT_TRUE(sBase.open(srcBase, roi, optsBase, &err)) << err.toStdString();
    ASSERT_TRUE(sBase.stepIncremental().ok);
    const auto finBase = sBase.finalizeAndVerify();
    ASSERT_TRUE(finBase.ok && finBase.publishable);
    std::vector<float> baseMid;
    ASSERT_TRUE(sBase.copySliceFloat32(nz / 2, &baseMid));

    // 1) Offline A running -> Online B arrives -> A yields safely -> B runs & publishes -> A pauses again -> resumes & finishes!
    auto srcA = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcA->open(dirA.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsA;
    optsA.exportOpts.outputDir = outA.path();
    optsA.taskId = QStringLiteral("offline_task_A");
    optsA.maxViewsPerIncrementalUnit = 15;
    LeapIncrementalReconSession sA;
    ASSERT_TRUE(sA.open(srcA, roi, optsA, &err)) << err.toStdString();

    sA.requestPause(QStringLiteral("Online scan B ready on GPU"));
    const auto stAPaused0 = sA.stepIncremental();
    EXPECT_TRUE(stAPaused0.ok);
    EXPECT_EQ(stAPaused0.state, SessionRunState::Paused);
    EXPECT_TRUE(sA.pauseStatus().paused);
    EXPECT_TRUE(sA.pauseStatus().gpuResourcesReleased);
    EXPECT_EQ(sA.pauseStatus().resumeGranularity, ResumeGranularity::InPlaceViewBatch);
    EXPECT_FALSE(sA.finalizeAndVerify().publishable);

    // Online B runs and publishes completely while A is parked!
    auto srcB = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcB->open(dirB.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsB;
    optsB.exportOpts.outputDir = outB.path();
    optsB.taskId = QStringLiteral("online_task_B");
    LeapIncrementalReconSession sB;
    ASSERT_TRUE(sB.open(srcB, roi, optsB, &err)) << err.toStdString();
    ASSERT_TRUE(sB.stepIncremental().ok);
    const auto finB = sB.finalizeAndVerify();
    ASSERT_TRUE(finB.ok && finB.publishable);
    EXPECT_EQ(finB.exportedSlices, nz);

    // Resume A, run to completion, and verify parity with uninterrupted baseline
    ASSERT_TRUE(sA.resumeFromPause(&err)) << err.toStdString();
    ASSERT_TRUE(sA.stepIncremental().ok);
    const auto finA = sA.finalizeAndVerify();
    ASSERT_TRUE(finA.ok && finA.publishable);
    std::vector<float> aMid;
    ASSERT_TRUE(sA.copySliceFloat32(nz / 2, &aMid));
    EXPECT_LT(compareVolumes(aMid, baseMid).relL2, 1e-4);

    // 2) Multi-pause + abnormal exit recovery after 30/60 views + parameter-change rejection!
    QTemporaryDir dirCrash, outCrash;
    ASSERT_TRUE(dirCrash.isValid() && outCrash.isValid());
    SessionWriterHelper wC{dirCrash.path()};
    wC.writeSessionJson(buildCbctSessionJson(QStringLiteral("crash_job_A"), g, 60, 60, 360.0));
    for (int i = 0; i < 16; ++i) { // 16 committed -> 15 ready (1 safe unit)
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wC.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    {
        auto srcC1 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcC1->open(dirCrash.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsC;
        optsC.exportOpts.outputDir = outCrash.path();
        optsC.taskId = QStringLiteral("crash_task_A");
        optsC.maxViewsPerIncrementalUnit = 15;
        LeapIncrementalReconSession sC1;
        ASSERT_TRUE(sC1.open(srcC1, roi, optsC, &err)) << err.toStdString();
        const auto st1 = sC1.stepIncremental();
        ASSERT_TRUE(st1.ok);
        EXPECT_EQ(st1.progress.processedUpToIndex, 15);
        // Pause #1
        sC1.requestPause(QStringLiteral("Preempt #1"));
        EXPECT_EQ(sC1.stepIncremental().state, SessionRunState::Paused);
        EXPECT_EQ(sC1.pauseStatus().pauseCount, 1);
        ASSERT_TRUE(sC1.resumeFromPause(&err)) << err.toStdString();
        // Feed 15 more views (17..31 -> 30 ready), run unit #2, then Pause #2 and destroy (abnormal exit!)
        for (int i = 16; i < 31; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            wC.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
        const auto st2 = sC1.stepIncremental();
        ASSERT_TRUE(st2.ok);
        EXPECT_EQ(st2.progress.processedUpToIndex, 30);
        sC1.requestPause(QStringLiteral("Preempt #2"));
        EXPECT_EQ(sC1.stepIncremental().state, SessionRunState::Paused);
        EXPECT_EQ(sC1.pauseStatus().pauseCount, 2);
        EXPECT_TRUE(sC1.pauseStatus().gpuResourcesReleased);
    }

    // Complete remaining views 32..60 on disk
    for (int i = 31; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wC.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    wC.writeFinalJson(QStringLiteral("Completed"), 60, true);

    // 2a) Recovery with modified recon parameter (SheppLogan vs RamLak) MUST be rejected as Conflict!
    {
        auto srcBad = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcBad->open(dirCrash.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsBad;
        optsBad.exportOpts.outputDir = outCrash.path();
        optsBad.taskId = QStringLiteral("crash_task_A");
        optsBad.filterKernel = FdkFilterKernel::SheppLogan;
        LeapIncrementalReconSession sBad;
        QString badErr;
        EXPECT_FALSE(sBad.open(srcBad, roi, optsBad, &badErr));
        EXPECT_EQ(sBad.state(), SessionRunState::Conflict);
    }

    // 2b) Recovery with matching parameters restores 30/60 views from checkpoint, processes ONLY 31..60, matches baseline!
    {
        auto srcC2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcC2->open(dirCrash.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsC2;
        optsC2.exportOpts.outputDir = outCrash.path();
        optsC2.taskId = QStringLiteral("crash_task_A");
        optsC2.maxViewsPerIncrementalUnit = 15;
        LeapIncrementalReconSession sC2;
        ASSERT_TRUE(sC2.open(srcC2, roi, optsC2, &err)) << err.toStdString();
        EXPECT_EQ(sC2.progress().processedUpToIndex, 30);
        const auto st2 = sC2.stepIncremental();
        ASSERT_TRUE(st2.ok);
        EXPECT_EQ(st2.newlyProcessedViews, 30);
        EXPECT_EQ(st2.progress.processedUpToIndex, 60);
        const auto finC2 = sC2.finalizeAndVerify();
        ASSERT_TRUE(finC2.ok && finC2.publishable) << finC2.errorText.toStdString();
        std::vector<float> recMid;
        ASSERT_TRUE(sC2.copySliceFloat32(nz / 2, &recMid));
        const CompareMetrics cm = compareVolumes(recMid, baseMid);
        EXPECT_LT(cm.relL2, 1e-4) << "Recovered result must match uninterrupted baseline! relL2=" << cm.relL2;
        EXPECT_GT(cm.pearson, 0.99999);
    }

    // 3) Non-interruptible volumetric MAR stage reports StageRestart honestly (never misleads as in-place!)
    QTemporaryDir outMar;
    ASSERT_TRUE(outMar.isValid());
    auto srcMar = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcMar->open(dirA.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsMar;
    optsMar.exportOpts.outputDir = outMar.path();
    optsMar.taskId = QStringLiteral("mar_stage_restart");
    optsMar.artifacts.mar.enabled = true;
    optsMar.artifacts.mar.method = MetalArtifactMethod::FsMar;
    LeapIncrementalReconSession sMar;
    ASSERT_TRUE(sMar.open(srcMar, roi, optsMar, &err)) << err.toStdString();
    sMar.requestPause(QStringLiteral("Yield before volumetric MAR"));
    const auto finMarPaused = sMar.finalizeAndVerify();
    EXPECT_TRUE(finMarPaused.ok);
    EXPECT_FALSE(finMarPaused.publishable);
    EXPECT_EQ(finMarPaused.state, SessionRunState::Paused);
    EXPECT_EQ(sMar.pauseStatus().parkedPhase, SessionExecutionPhase::Stage2VolumetricMarBhc);
    EXPECT_EQ(sMar.pauseStatus().resumeGranularity, ResumeGranularity::StageRestart);
    ASSERT_TRUE(sMar.resumeFromPause(&err)) << err.toStdString();
    const auto finMarDone = sMar.finalizeAndVerify();
    ASSERT_TRUE(finMarDone.ok && finMarDone.publishable && finMarDone.stage2Completed) << finMarDone.errorText.toStdString();
}

TEST(CtReconStreaming, SamePixelsPoseTrustMatrixPreviewAllowedButNonMeasuredNeverPublishes) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 40;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 19.5;
    g.totalFrames = 36;
    g.projsPerTurn = 36;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -1.0, 1.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    struct PoseCase {
        QString name;
        PoseSource poseSource;
        bool poseTrusted;
        QString timeSource;
        bool expectPublishable;
    };
    const std::vector<PoseCase> cbctCases = {
        {QStringLiteral("measured_trusted"), PoseSource::Measured, true, QStringLiteral("HardwareExposureSync"), true},
        {QStringLiteral("interpolated_pose"), PoseSource::Interpolated, false, QStringLiteral("HostReceipt"), false},
        {QStringLiteral("missing_timesource"), PoseSource::Measured, true, QStringLiteral("Missing"), false},
        {QStringLiteral("hostreceipt_timesource"), PoseSource::Measured, true, QStringLiteral("HostReceipt"), false},
    };

    for (const auto &tc : cbctCases) {
        QTemporaryDir d, outD;
        ASSERT_TRUE(d.isValid() && outD.isValid());
        SessionWriterHelper w{d.path()};
        w.writeSessionJson(buildCbctSessionJson(tc.name, g, 36, 36, 360.0));
        for (int i = 0; i < 36; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, 120.0, tc.poseSource, tc.poseTrusted,
                                         QStringLiteral("single-f32-v1"), false, tc.timeSource);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 36, true);

        auto src = std::make_shared<CommittedStreamProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(d.path(), &err)) << tc.name.toStdString() << ": " << err.toStdString();
        IncrementalSessionOptions opts;
        opts.exportOpts.outputDir = outD.path();
        opts.allowUnverifiedPreview = true;
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();

        const auto st = s.stepIncremental();
        EXPECT_TRUE(st.ok) << tc.name.toStdString();
        const auto pv = s.getPreviewSlice(0.0);
        EXPECT_TRUE(pv.ok) << tc.name.toStdString();
        if (!tc.expectPublishable) {
            EXPECT_TRUE(pv.isProvisional) << tc.name.toStdString();
            EXPECT_FALSE(pv.isFinalOfficial) << tc.name.toStdString();
            EXPECT_EQ(st.progress.reusableOfficialViewsCommitted, 0) << tc.name.toStdString();
        }

        const auto fin = s.finalizeAndVerify();
        EXPECT_EQ(fin.publishable, tc.expectPublishable) << tc.name.toStdString();
        if (tc.expectPublishable) {
            EXPECT_EQ(fin.exportedSlices, nz);
        } else {
            EXPECT_EQ(fin.exportedSlices, 0) << tc.name.toStdString();
        }
    }

    // 2) Helical dual-axis SZ/DZ sync out-of-tolerance (100% frames present):
    //    provisional slab preview works, but NEVER publishes official slices!
    QTemporaryDir helDir, helOut;
    ASSERT_TRUE(helDir.isValid() && helOut.isValid());
    const int nHel = 72;
    const int detCols = 48, detRows = 32;
    const std::vector<float> dummyProj(static_cast<std::size_t>(detCols) * detRows, 0.05f);
    QJsonObject hSess;
    hSess.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
    hSess.insert(QStringLiteral("schemaVersion"), 1);
    hSess.insert(QStringLiteral("runId"), QStringLiteral("hel_szdz_drift"));
    hSess.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
    hSess.insert(QStringLiteral("plannedTrajectory"),
                 QJsonObject{{QStringLiteral("plannedProjectionCount"), nHel},
                             {QStringLiteral("projsPerTurn"), 36},
                             {QStringLiteral("plannedStartAngleDeg"), 0.0},
                             {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                             {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                             {QStringLiteral("helical"),
                              QJsonObject{{QStringLiteral("enabled"), true},
                                          {QStringLiteral("plannedPitchMmPerTurn"), 12.0},
                                          {QStringLiteral("plannedTurns"), 2.0},
                                          {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                          {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                          {QStringLiteral("szOriginMm"), 100.0},
                                          {QStringLiteral("dzOriginMm"), 102.0},
                                          {QStringLiteral("szToObjectZSign"), 1}}}});
    hSess.insert(QStringLiteral("geometry"),
                 QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("calib-h1")},
                             {QStringLiteral("sodMm"), 200.0},
                             {QStringLiteral("sddMm"), 400.0},
                             {QStringLiteral("detector"),
                              QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                          {QStringLiteral("modeId"), QStringLiteral("M0")},
                                          {QStringLiteral("binX"), 1},
                                          {QStringLiteral("binY"), 1},
                                          {QStringLiteral("rawWidth"), detCols},
                                          {QStringLiteral("rawHeight"), detRows},
                                          {QStringLiteral("pixelWidthMm"), 1.0},
                                          {QStringLiteral("pixelHeightMm"), 1.0},
                                          {QStringLiteral("clockwiseDegrees"), 0},
                                          {QStringLiteral("flipX"), false},
                                          {QStringLiteral("flipY"), false},
                                          {QStringLiteral("roi"), QJsonArray{0, 0, detCols, detRows}},
                                          {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                          {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                          {QStringLiteral("corResidualPx"), 0.0}}}});
    hSess.insert(QStringLiteral("intensity"),
                 QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                             {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                             {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                             {QStringLiteral("appliedCorrections"),
                              QJsonObject{{QStringLiteral("offsetApplied"), true},
                                          {QStringLiteral("gainApplied"), true},
                                          {QStringLiteral("defectMapApplied"), true}}}});
    hSess.insert(QStringLiteral("validationPolicy"),
                 QJsonObject{{QStringLiteral("szDzSyncToleranceMm"), 0.05}});

    SessionWriterHelper wH{helDir.path()};
    wH.writeSessionJson(hSess);
    for (int i = 0; i < nHel; ++i) {
        const double sz = 100.0 + static_cast<double>(i) * (12.0 / 36.0);
        const double dzDrift = (i == 40) ? 0.25 : 0.0;
        wH.appendProjectionFloat32Raw(i + 1, dummyProj, detCols, detRows,
                                      static_cast<double>(i) * 10.0, sz, sz + 2.0 + dzDrift, 120.0,
                                      PoseSource::Measured, true, QStringLiteral("single-f32-v1"), false,
                                      QStringLiteral("HardwareExposureSync"));
    }
    wH.writeFinalJson(QStringLiteral("Completed"), nHel, true);

    auto srcH = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(srcH->open(helDir.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsH;
    optsH.exportOpts.outputDir = helOut.path();
    optsH.allowUnverifiedPreview = true;
    HelicalIncrementalReconSession sH;
    const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};
    ASSERT_TRUE(sH.open(srcH, hRoi, optsH, &err)) << err.toStdString();
    const auto stH = sH.stepIncremental();
    EXPECT_TRUE(stH.ok);
    EXPECT_EQ(stH.progress.reusableOfficialSlabsCompleted, 0);
    const auto pvH = sH.getPreviewSlice(11.0);
    EXPECT_TRUE(pvH.ok && pvH.isProvisional && !pvH.isFinalOfficial);
    const auto finH = sH.finalizeAndVerify();
    EXPECT_FALSE(finH.publishable);
    EXPECT_EQ(finH.exportedSlices, 0);
}

TEST(CtReconStreaming, CpuOnlyRegressionOffsetHalfFanOnlineOfflineAndTxParity) {
    // Explicit CPU-only regression covering all modes reported under LEAP_GPU=None
    // (runs on CPU even when a CUDA GPU is present on the host!).
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 80;
    g.detRows = 48;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 39.5;
    g.vCenterPx = 23.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;
    g.txOffset.enabled = true;
    g.txOffset.txCenterMm = 120.0;
    g.txOffset.txActualMm = 130.0; // tau = +10 mm
    g.txOffset.txSignToDetectorU = 1;
    g.offsetScan = true;

    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -2.5, 2.5};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 17.0, 6.0, -4.0);
    LeapReconBackend cpuLeap(/*forceCpu=*/true);
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

    std::vector<float> offVol;
    ASSERT_TRUE(cpuLeap.reconstructVolumeFromProjections(g, roi, fp.projections, HardwareProfile::CpuOnly, &offVol));
    const std::size_t sliceN = static_cast<std::size_t>(nx) * ny;
    std::vector<float> offMid(offVol.begin() + static_cast<std::size_t>(nz / 2) * sliceN,
                              offVol.begin() + static_cast<std::size_t>(nz / 2 + 1) * sliceN);

    // Online CPU-only TX-offset incremental session in 2 batches -> must match CPU offline tightly!
    QTemporaryDir runDir, outDir;
    ASSERT_TRUE(runDir.isValid() && outDir.isValid());
    SessionWriterHelper w{runDir.path()};
    w.writeSessionJson(buildCbctSessionJson(QStringLiteral("cpu_only_tx_parity"), g, 60, 60, 360.0));
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
    }
    w.writeFinalJson(QStringLiteral("Completed"), 60, true);

    auto src = std::make_shared<CommittedStreamProjectionSource>();
    QString err;
    ASSERT_TRUE(src->open(runDir.path(), &err)) << err.toStdString();
    IncrementalSessionOptions opts;
    opts.exportOpts.outputDir = outDir.path();
    opts.hardwareProfile = HardwareProfile::CpuOnly;
    opts.maxViewsPerIncrementalUnit = 20;
    LeapIncrementalReconSession s;
    ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
    ASSERT_TRUE(s.stepIncremental().ok);
    const auto fin = s.finalizeAndVerify();
    ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();

    std::vector<float> onMid;
    ASSERT_TRUE(s.copySliceFloat32(nz / 2, &onMid));
    const CompareMetrics cm = compareVolumes(onMid, offMid);
    EXPECT_LT(cm.relL2, 0.02) << "CPU-only TX online vs offline relL2=" << cm.relL2;
    EXPECT_GT(cm.pearson, 0.999) << "CPU-only TX online vs offline pearson=" << cm.pearson;

    // Verify off-center pin (6, -4) is faithfully reconstructed well above cylinder background on CPU-only!
    const int pinIx = std::clamp(static_cast<int>(std::floor((6.0 - roi.xMinMm) / g.voxelWidthMm)), 0, nx - 1);
    const int pinIy = std::clamp(static_cast<int>(std::floor((-4.0 - roi.yMinMm) / g.voxelWidthMm)), 0, ny - 1);
    const int bgIx = std::clamp(static_cast<int>(std::floor((-6.0 - roi.xMinMm) / g.voxelWidthMm)), 0, nx - 1);
    const int bgIy = std::clamp(static_cast<int>(std::floor((4.0 - roi.yMinMm) / g.voxelWidthMm)), 0, ny - 1);
    EXPECT_GT(onMid[static_cast<std::size_t>(pinIy) * nx + pinIx],
              onMid[static_cast<std::size_t>(bgIy) * nx + bgIx] + 0.02f);
}

TEST(CtReconStreaming, ConcurrentPausePreemptionAndFinalizeCompletionRace) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 40;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 19.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -1.5, 1.5};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend leap;
    const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::Balanced);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    QTemporaryDir dirCbct, outBase, outPreempt, outRace;
    ASSERT_TRUE(dirCbct.isValid() && outBase.isValid() && outPreempt.isValid() && outRace.isValid());
    SessionWriterHelper w{dirCbct.path()};
    w.writeSessionJson(buildCbctSessionJson(QStringLiteral("concurrent_cbct_run"), g, 60, 60, 360.0));
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    w.writeFinalJson(QStringLiteral("Completed"), 60, true);

    // Baseline
    QString err;
    auto srcBase = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(srcBase->open(dirCbct.path(), &err)) << err.toStdString();
    IncrementalSessionOptions optsBase;
    optsBase.exportOpts.outputDir = outBase.path();
    optsBase.maxViewsPerIncrementalUnit = 10;
    LeapIncrementalReconSession sBase;
    ASSERT_TRUE(sBase.open(srcBase, roi, optsBase, &err)) << err.toStdString();
    ASSERT_TRUE(sBase.stepIncremental().ok);
    ASSERT_TRUE(sBase.finalizeAndVerify().publishable);
    std::vector<float> baseMid;
    ASSERT_TRUE(sBase.copySliceFloat32(nz / 2, &baseMid));

    // 1) Mid-execution concurrent preemption from control thread while worker runs stepIncremental()
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        IncrementalSessionOptions opts;
        opts.exportOpts.outputDir = outPreempt.path();
        opts.taskId = QStringLiteral("concurrent_preempt_cbct");
        opts.maxViewsPerIncrementalUnit = 5;
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();

        std::atomic<bool> workerStarted{false};
        IncrementalStepResult stepRes;
        std::thread worker([&]() {
            workerStarted.store(true, std::memory_order_release);
            stepRes = s.stepIncremental();
        });
        while (!workerStarted.load(std::memory_order_acquire)) {
            std::this_thread::yield();
        }
        s.requestPause(QStringLiteral("Control thread preempt mid-step"));
        worker.join();

        EXPECT_TRUE(stepRes.ok);
        const SessionRunState stAfter = s.state();
        EXPECT_TRUE(stAfter == SessionRunState::Paused || stAfter == SessionRunState::Pausing);
        if (stAfter == SessionRunState::Pausing) {
            const auto parkRes = s.stepIncremental();
            EXPECT_TRUE(parkRes.ok);
            EXPECT_EQ(parkRes.state, SessionRunState::Paused);
        }
        EXPECT_EQ(s.state(), SessionRunState::Paused);
        EXPECT_TRUE(s.pauseStatus().paused);
        EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);

        ASSERT_TRUE(s.resumeFromPause(&err)) << err.toStdString();
        ASSERT_TRUE(s.stepIncremental().ok);
        const auto fin = s.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        EXPECT_EQ(s.state(), SessionRunState::Completed);
        std::vector<float> mid;
        ASSERT_TRUE(s.copySliceFloat32(nz / 2, &mid));
        EXPECT_LT(compareVolumes(mid, baseMid).relL2, 1e-4);

        // Requesting pause AFTER Completed MUST NEVER resurrect Completed back into Pausing!
        s.requestPause(QStringLiteral("Late pause after completion"));
        EXPECT_EQ(s.state(), SessionRunState::Completed);
        EXPECT_FALSE(s.pauseStatus().pauseRequested);
    }

    // 2) Finalize completion vs concurrent control-thread requestPause() race (repeated stress iterations)
    for (int iter = 0; iter < 6; ++iter) {
        QTemporaryDir iterOut;
        ASSERT_TRUE(iterOut.isValid());
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        IncrementalSessionOptions opts;
        opts.exportOpts.outputDir = iterOut.path();
        opts.taskId = QStringLiteral("race_cbct_%1").arg(iter);
        opts.maxViewsPerIncrementalUnit = 20;
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_TRUE(s.stepIncremental().ok);

        std::atomic<bool> finStarted{false};
        std::atomic<bool> finDone{false};
        IncrementalFinalizeResult fin;
        std::thread worker([&]() {
            finStarted.store(true, std::memory_order_release);
            fin = s.finalizeAndVerify();
            finDone.store(true, std::memory_order_release);
        });
        std::thread ctrl([&]() {
            while (!finStarted.load(std::memory_order_acquire)) {
                std::this_thread::yield();
            }
            if (iter % 2 == 1) {
                std::this_thread::sleep_for(std::chrono::milliseconds(iter));
            }
            while (!finDone.load(std::memory_order_acquire)) {
                s.requestPause(QStringLiteral("Race pause iter %1").arg(iter));
                std::this_thread::yield();
            }
            s.requestPause(QStringLiteral("Post-done pause iter %1").arg(iter));
        });
        worker.join();
        ctrl.join();

        EXPECT_TRUE(fin.ok);
        if (fin.publishable) {
            // Once Completed, state MUST stay Completed (NEVER overwritten to Pausing!)
            EXPECT_EQ(fin.state, SessionRunState::Completed);
            EXPECT_EQ(s.state(), SessionRunState::Completed);
            EXPECT_FALSE(s.pauseStatus().pauseRequested);
        } else {
            EXPECT_EQ(fin.state, SessionRunState::Paused);
            EXPECT_EQ(s.state(), SessionRunState::Paused);
            EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);
            ASSERT_TRUE(s.resumeFromPause(&err)) << err.toStdString();
            const auto fin2 = s.finalizeAndVerify();
            ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
            EXPECT_EQ(s.state(), SessionRunState::Completed);
        }
    }

    // 3) Helical concurrent preemption + finalize race + resume rejects tampered scan_session.json
    {
        QTemporaryDir dirH, outH;
        ASSERT_TRUE(dirH.isValid() && outH.isValid());
        const int hViews = 36;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 2.0;
        hp.rebinRows = 32;

        auto makeHelicalSessionJson = [&](const QString &calibVer) {
            QJsonObject sj;
            sj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
            sj.insert(QStringLiteral("schemaVersion"), 1);
            sj.insert(QStringLiteral("runId"), QStringLiteral("concurrent_helical_run"));
            sj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
            sj.insert(QStringLiteral("plannedTrajectory"),
                      QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                                  {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                                  {QStringLiteral("plannedStartAngleDeg"), 0.0},
                                  {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                                  {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                                  {QStringLiteral("helical"),
                                   QJsonObject{{QStringLiteral("enabled"), true},
                                               {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                               {QStringLiteral("plannedTurns"), hp.turns},
                                               {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                               {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                               {QStringLiteral("szOriginMm"), 100.0},
                                               {QStringLiteral("dzOriginMm"), 105.0},
                                               {QStringLiteral("szToObjectZSign"), 1}}}});
            sj.insert(QStringLiteral("geometry"),
                      QJsonObject{{QStringLiteral("geomCalibVersion"), calibVer},
                                  {QStringLiteral("sodMm"), hp.sodMm},
                                  {QStringLiteral("sddMm"), hp.sddMm},
                                  {QStringLiteral("detector"),
                                   QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                               {QStringLiteral("modeId"), QStringLiteral("M0")},
                                               {QStringLiteral("binX"), 1},
                                               {QStringLiteral("binY"), 1},
                                               {QStringLiteral("rawWidth"), hp.detCols},
                                               {QStringLiteral("rawHeight"), hp.detRows},
                                               {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                               {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                               {QStringLiteral("clockwiseDegrees"), 0},
                                               {QStringLiteral("flipX"), false},
                                               {QStringLiteral("flipY"), false},
                                               {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                               {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                               {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                               {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                               {QStringLiteral("corResidualPx"), 0.0}}}});
            sj.insert(QStringLiteral("intensity"),
                      QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                                  {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                                  {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                                  {QStringLiteral("endianness"), QStringLiteral("Little")},
                                  {QStringLiteral("headerBytes"), 0},
                                  {QStringLiteral("validBits"), 32}});
            return sj;
        };

        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};
        SessionWriterHelper wh{dirH.path()};
        wh.writeSessionJson(makeHelicalSessionJson(QStringLiteral("calib-h-conc-v1")));
        std::vector<float> dummyProj(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.25f);
        for (int i = 0; i < hViews; ++i) {
            const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
            const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
            wh.appendProjectionFloat32Raw(i + 1, dummyProj, hp.detCols, hp.detRows, ang,
                                          100.0 + i * dzF, 105.0 + i * dzF, 120.0);
        }
        wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);

        auto srcH = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcH->open(dirH.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsH;
        optsH.exportOpts.outputDir = outH.path();
        optsH.taskId = QStringLiteral("concurrent_helical_task");
        HelicalIncrementalReconSession sH;
        ASSERT_TRUE(sH.open(srcH, hRoi, optsH, &err)) << err.toStdString();

        std::atomic<bool> hStarted{false};
        IncrementalStepResult hStep;
        std::thread hw([&]() {
            hStarted.store(true, std::memory_order_release);
            hStep = sH.stepIncremental();
        });
        while (!hStarted.load(std::memory_order_acquire)) std::this_thread::yield();
        sH.requestPause(QStringLiteral("Helical concurrent preempt"));
        hw.join();
        EXPECT_TRUE(hStep.ok);
        if (sH.state() == SessionRunState::Pausing) {
            EXPECT_EQ(sH.stepIncremental().state, SessionRunState::Paused);
        }
        EXPECT_EQ(sH.state(), SessionRunState::Paused);
        EXPECT_TRUE(sH.pauseStatus().gpuResourcesReleased);

        // Resume succeeds cleanly before tampering, then finalize & verify Completed resists late requestPause
        ASSERT_TRUE(sH.resumeFromPause(&err)) << err.toStdString();
        const auto hFin = sH.finalizeAndVerify();
        ASSERT_TRUE(hFin.ok && hFin.publishable) << hFin.errorText.toStdString();
        sH.requestPause(QStringLiteral("Late helical pause after completion"));
        EXPECT_EQ(sH.state(), SessionRunState::Completed);
        EXPECT_FALSE(sH.pauseStatus().pauseRequested);

        // Separate helical session: tampering scan_session.json while paused MUST reject resume as Conflict!
        QTemporaryDir outH2;
        ASSERT_TRUE(outH2.isValid());
        auto srcH2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcH2->open(dirH.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsH2;
        optsH2.exportOpts.outputDir = outH2.path();
        optsH2.taskId = QStringLiteral("helical_tamper_resume");
        HelicalIncrementalReconSession sH2;
        ASSERT_TRUE(sH2.open(srcH2, hRoi, optsH2, &err)) << err.toStdString();
        sH2.requestPause(QStringLiteral("Pause before input tamper"));
        EXPECT_EQ(sH2.stepIncremental().state, SessionRunState::Paused);

        wh.writeSessionJson(makeHelicalSessionJson(QStringLiteral("tampered-v99")));

        QString resumeErr;
        EXPECT_FALSE(sH2.resumeFromPause(&resumeErr));
        EXPECT_EQ(sH2.state(), SessionRunState::Conflict);
    }
}

TEST(CtReconStreaming, StationCalibratedOptionalGatePreservesImageHashCheckAndLegacy) {
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 48;
    g.detRows = 32;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 23.5;
    g.vCenterPx = 15.5;
    g.totalFrames = 24;
    g.projsPerTurn = 24;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-10.0, 10.0, -10.0, 10.0, -1.0, 1.0};
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<float> proj(frameN, 0.2f);
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto writeRun = [&](const QString &dirPath, const QString &runId, int calMode) {
        // calMode: -1 = omitted (legacy v1), 0 = false, 1 = true
        SessionWriterHelper w{dirPath};
        QJsonObject sj = buildCbctSessionJson(runId, g, 24, 24, 360.0);
        if (calMode == 0) sj.insert(QStringLiteral("stationCalibrated"), false);
        else if (calMode == 1) sj.insert(QStringLiteral("stationCalibrated"), true);
        w.writeSessionJson(sj);
        for (int i = 0; i < 24; ++i) {
            w.appendProjectionFloat32Raw(i + 1, proj, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 24, true);
    };

    // Case A: stationCalibrated == false with intact files -> online & offline verify hashes OK, reject publish!
    QTemporaryDir dirUncal, outUncal;
    ASSERT_TRUE(dirUncal.isValid() && outUncal.isValid());
    writeRun(dirUncal.path(), QStringLiteral("uncal_run"), 0);

    QString err;
    auto onlineUncal = std::make_shared<CommittedStreamProjectionSource>();
    ASSERT_TRUE(onlineUncal->open(dirUncal.path(), &err)) << err.toStdString();
    EXPECT_FALSE(onlineUncal->header().stationCalibrated);
    const FinalManifestVerification mvOn = onlineUncal->verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    EXPECT_TRUE(mvOn.ok);
    EXPECT_FALSE(mvOn.publishable);
    EXPECT_EQ(mvOn.finalState, SessionRunState::Completed);
    EXPECT_TRUE(mvOn.errorText.contains(QStringLiteral("stationCalibrated"), Qt::CaseInsensitive));

    OfflineDatasetProjectionSource offlineUncal;
    ASSERT_TRUE(offlineUncal.open(dirUncal.path(), &err)) << err.toStdString();
    EXPECT_FALSE(offlineUncal.header().stationCalibrated);
    const FinalManifestVerification mvOff = offlineUncal.verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    EXPECT_TRUE(mvOff.ok);
    EXPECT_FALSE(mvOff.publishable);
    EXPECT_EQ(mvOff.finalState, SessionRunState::Completed);

    // Inspection/preview still works, but official finalize/publish is blocked!
    IncrementalSessionOptions optsUncal;
    optsUncal.exportOpts.outputDir = outUncal.path();
    LeapIncrementalReconSession sUncal;
    ASSERT_TRUE(sUncal.open(onlineUncal, roi, optsUncal, &err)) << err.toStdString();
    ASSERT_TRUE(sUncal.stepIncremental().ok);
    const auto pv = sUncal.getPreviewSlice(0.0);
    EXPECT_TRUE(pv.ok);
    EXPECT_TRUE(pv.isProvisional);
    EXPECT_FALSE(pv.isFinalOfficial);
    const auto finUncal = sUncal.finalizeAndVerify();
    EXPECT_TRUE(finUncal.ok);
    EXPECT_FALSE(finUncal.publishable);
    EXPECT_EQ(finUncal.exportedSlices, 0);
    EXPECT_FALSE(finUncal.confirmedHistoricalCor.valid);

    // Case B: stationCalibrated == false AND corrupted image file on disk -> image SHA-256 check MUST still run and fail as Conflict!
    CommittedProjectionRecord rec1;
    ASSERT_TRUE(onlineUncal->readProjectionRecord(1, &rec1, &err)) << err.toStdString();
    const QString firstProjPath = QDir(dirUncal.path()).filePath(rec1.relativePath);
    QFile pf(firstProjPath);
    ASSERT_TRUE(pf.open(QIODevice::ReadWrite));
    QByteArray rawImg = pf.readAll();
    ASSERT_GT(rawImg.size(), 4);
    rawImg[0] = static_cast<char>(rawImg[0] ^ 0x5A);
    pf.seek(0);
    pf.write(rawImg);
    pf.close();

    const FinalManifestVerification mvCorruptOn = onlineUncal->verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    EXPECT_FALSE(mvCorruptOn.ok);
    EXPECT_FALSE(mvCorruptOn.publishable);
    EXPECT_EQ(mvCorruptOn.finalState, SessionRunState::Conflict);

    const FinalManifestVerification mvCorruptOff = offlineUncal.verifyFinalManifestIntegrity(/*verifyImageFilesSha256=*/true);
    EXPECT_FALSE(mvCorruptOff.ok);
    EXPECT_FALSE(mvCorruptOff.publishable);
    EXPECT_EQ(mvCorruptOff.finalState, SessionRunState::Conflict);

    // Case C: omitted stationCalibrated (legacy v1) and explicit stationCalibrated == true both remain publishable!
    for (int mode : {-1, 1}) {
        QTemporaryDir d;
        ASSERT_TRUE(d.isValid());
        writeRun(d.path(), QStringLiteral("cal_mode_%1").arg(mode), mode);
        CommittedStreamProjectionSource onSrc;
        ASSERT_TRUE(onSrc.open(d.path(), &err)) << err.toStdString();
        EXPECT_TRUE(onSrc.header().stationCalibrated);
        const auto mv1 = onSrc.verifyFinalManifestIntegrity(true);
        EXPECT_TRUE(mv1.ok && mv1.publishable) << mv1.errorText.toStdString();

        OfflineDatasetProjectionSource offSrc;
        ASSERT_TRUE(offSrc.open(d.path(), &err)) << err.toStdString();
        EXPECT_TRUE(offSrc.header().stationCalibrated);
        const auto mv2 = offSrc.verifyFinalManifestIntegrity(true);
        EXPECT_TRUE(mv2.ok && mv2.publishable) << mv2.errorText.toStdString();
    }
}

TEST(CtReconStreaming, CheckpointMultiSlabAtomicRestoreFaultInjectionAndWriteFailure) {
    auto amplitudeRatio = [](const std::vector<float> &x, const std::vector<float> &b) -> double {
        if (x.size() != b.size() || b.empty()) return -1.0;
        double dotXB = 0.0, dotBB = 0.0;
        for (std::size_t i = 0; i < b.size(); ++i) {
            dotXB += static_cast<double>(x[i]) * static_cast<double>(b[i]);
            dotBB += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        }
        return (dotBB > 1e-18) ? (dotXB / dotBB) : -1.0;
    };

    auto sliceTiffPath = [](const QString &dir, const IncrementalSessionOptions &opts, int iz) -> QString {
        return QDir(dir).filePath(QStringLiteral("%1_%2.tif").arg(opts.exportOpts.filePrefix).arg(iz, 4, 10, QLatin1Char('0')));
    };

    auto readFileBytes = [](const QString &path) -> QByteArray {
        QFile f(path);
        if (!f.open(QIODevice::ReadOnly)) return {};
        return f.readAll();
    };

    // ------------------------------------------------------------------------
    // 1) Circular CBCT multi-slab (>= 2 slabs, 36 slices, CpuOnly, 10 views/unit)
    //    Matches exact review repro fixture + normal u16 TIFF check + fault injections!
    // ------------------------------------------------------------------------
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 80;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 39.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-14.0, 14.0, -14.0, 14.0, -9.0, 9.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    ASSERT_EQ(nz, 36);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 11.0, 4.0, -3.0);
    LeapReconBackend cpuLeap(/*forceCpu=*/true);
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    QTemporaryDir dirCbct, outBase;
    ASSERT_TRUE(dirCbct.isValid() && outBase.isValid());
    SessionWriterHelper wCbct{dirCbct.path()};
    wCbct.writeSessionJson(buildCbctSessionJson(QStringLiteral("cbct_multislab_ck"), g, 60, 60, 360.0));
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wCbct.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    wCbct.writeFinalJson(QStringLiteral("Completed"), 60, true);

    QString err;

    // Baseline uninterrupted run
    auto makeCbctOpts = [&](const QString &outDir, const QString &tid, std::uint64_t capBytes = 0) {
        IncrementalSessionOptions o;
        o.exportOpts.outputDir = outDir;
        o.exportOpts.bitDepth = OutputBitDepth::UInt16;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.taskId = tid;
        o.maxViewsPerIncrementalUnit = 10;
        o.maxResidentVolumeBytesOverride = capBytes;
        return o;
    };

    std::vector<float> baseMid;
    QByteArray baseMidTiffBytes;
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession sBase;
        const auto baseOpts = makeCbctOpts(outBase.path(), QStringLiteral("base_cbct"));
        ASSERT_TRUE(sBase.open(src, roi, baseOpts, &err)) << err.toStdString();
        ASSERT_GE(sBase.progress().totalSlabs, 2); // CpuOnly 36 slices -> 32 + 4 (2 resident slabs)
        ASSERT_TRUE(sBase.stepIncremental().ok);
        const auto fin = sBase.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        ASSERT_TRUE(sBase.copySliceFloat32(nz / 2, &baseMid));
        baseMidTiffBytes = readFileBytes(sliceTiffPath(outBase.path(), baseOpts, nz / 2));
        ASSERT_FALSE(baseMidTiffBytes.isEmpty());
    }

    // Exact review repro sequence: stepIncremental through all 60 views -> requestPause -> stepIncremental -> Paused -> destroy
    auto runCbctPauseAt60 = [&](const QString &outDir, const QString &tid, QString *outCkDir) {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(outDir, tid);
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_GE(s.progress().totalSlabs, 2);
        const auto st = s.stepIncremental();
        ASSERT_TRUE(st.ok) << st.errorText.toStdString();
        ASSERT_EQ(st.progress.processedUpToIndex, 60);
        s.requestPause(QStringLiteral("Pause after 60 views across >=2 resident slabs"));
        const auto stP = s.stepIncremental();
        ASSERT_TRUE(stP.ok) << stP.errorText.toStdString();
        ASSERT_EQ(stP.state, SessionRunState::Paused);
        EXPECT_TRUE(s.pauseStatus().paused);
        EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);
        EXPECT_TRUE(s.pauseStatus().checkpointPersisted);
        EXPECT_TRUE(s.pauseStatus().checkpointError.isEmpty());
        *outCkDir = s.pauseStatus().taskCheckpointDir;
        ASSERT_TRUE(QFileInfo::exists(QDir(*outCkDir).filePath(QStringLiteral("slab_0.bin"))));
        ASSERT_TRUE(QFileInfo::exists(QDir(*outCkDir).filePath(QStringLiteral("slab_1.bin"))));
    };

    // 1a) Normal multi-slab pause -> restart -> finalize: verify float32 amplitude ratio ~1.0 AND u16 TIFF match!
    {
        QTemporaryDir outNorm;
        ASSERT_TRUE(outNorm.isValid());
        QString ckDir;
        runCbctPauseAt60(outNorm.path(), QStringLiteral("cbct_norm"), &ckDir);

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, makeCbctOpts(outNorm.path(), QStringLiteral("cbct_norm")), &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 60);
        EXPECT_TRUE(s2.pauseStatus().checkpointPersisted);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin2 = s2.finalizeAndVerify();
        ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
        ASSERT_EQ(fin2.exportedSlices, nz);
        std::vector<float> mid2;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid2));
        EXPECT_NEAR(amplitudeRatio(mid2, baseMid), 1.0, 1e-3);
        EXPECT_LT(compareVolumes(mid2, baseMid).relL2, 1e-4);
        const QByteArray u16Bytes = readFileBytes(sliceTiffPath(outNorm.path(), makeCbctOpts(outNorm.path(), QStringLiteral("cbct_norm")), nz / 2));
        EXPECT_EQ(u16Bytes, baseMidTiffBytes);
    }

    // 1b) Fault #1: Truncate slab_1.bin to 0 bytes -> restart MUST NOT double-accumulate slab_0 (ratio ~1.0, NOT 2.0!)
    {
        QTemporaryDir outTrunc;
        ASSERT_TRUE(outTrunc.isValid());
        QString ckDir;
        runCbctPauseAt60(outTrunc.path(), QStringLiteral("cbct_trunc"), &ckDir);

        QFile s1(QDir(ckDir).filePath(QStringLiteral("slab_1.bin")));
        ASSERT_TRUE(s1.open(QIODevice::WriteOnly | QIODevice::Truncate));
        s1.close();
        ASSERT_EQ(QFileInfo(QDir(ckDir).filePath(QStringLiteral("slab_1.bin"))).size(), 0);

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, makeCbctOpts(outTrunc.path(), QStringLiteral("cbct_trunc")), &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        EXPECT_FALSE(s2.pauseStatus().checkpointPersisted);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin2 = s2.finalizeAndVerify();
        ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
        std::vector<float> mid2;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid2));
        EXPECT_NEAR(amplitudeRatio(mid2, baseMid), 1.0, 1e-3);
        EXPECT_LT(compareVolumes(mid2, baseMid).relL2, 1e-4);
        const QByteArray u16Bytes = readFileBytes(sliceTiffPath(outTrunc.path(), makeCbctOpts(outTrunc.path(), QStringLiteral("cbct_trunc")), nz / 2));
        EXPECT_EQ(u16Bytes, baseMidTiffBytes);
    }

    // 1c) Fault #2a: Replace checkpoint.json "slabs" with [] -> MUST NOT return LoadedValid with zeros (ratio ~1.0, NOT 0.0!)
    {
        QTemporaryDir outEmpty;
        ASSERT_TRUE(outEmpty.isValid());
        QString ckDir;
        runCbctPauseAt60(outEmpty.path(), QStringLiteral("cbct_empty_slabs"), &ckDir);

        const QString jsonPath = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jsonPath)).object();
        obj.insert(QStringLiteral("slabs"), QJsonArray{});
        writeBytesChecked(jsonPath, QJsonDocument(obj).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, makeCbctOpts(outEmpty.path(), QStringLiteral("cbct_empty_slabs")), &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin2 = s2.finalizeAndVerify();
        ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
        std::vector<float> mid2;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid2));
        EXPECT_NEAR(amplitudeRatio(mid2, baseMid), 1.0, 1e-3);
    }

    // 1d) Fault #2b: Remove ONLY slab_1 from checkpoint.json "slabs" (1 slab missing, valid JSON!) + duplicate/OOB/layout checks
    {
        QTemporaryDir outMissing;
        ASSERT_TRUE(outMissing.isValid());
        QString ckDir;
        runCbctPauseAt60(outMissing.path(), QStringLiteral("cbct_missing_one"), &ckDir);

        const QString jsonPath = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        const QJsonObject origObj = QJsonDocument::fromJson(readFileBytes(jsonPath)).object();
        const QJsonArray origSlabs = origObj.value(QStringLiteral("slabs")).toArray();
        ASSERT_GE(origSlabs.size(), 2);

        // Keep only slab_0 (drop slab_1)
        QJsonObject dropOne = origObj;
        dropOne.insert(QStringLiteral("slabs"), QJsonArray{origSlabs[0]});
        writeBytesChecked(jsonPath, QJsonDocument(dropOne).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, makeCbctOpts(outMissing.path(), QStringLiteral("cbct_missing_one")), &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);

        // Also verify duplicate slab entry and out-of-range slabIndex are rejected directly!
        QJsonObject dupObj = origObj;
        dupObj.insert(QStringLiteral("slabs"), QJsonArray{origSlabs[0], origSlabs[0]});
        writeBytesChecked(jsonPath, QJsonDocument(dupObj).toJson(QJsonDocument::Indented));
        LeapIncrementalReconSession sDup;
        ASSERT_TRUE(sDup.open(src2, roi, makeCbctOpts(outMissing.path(), QStringLiteral("cbct_missing_one")), &err)) << err.toStdString();
        EXPECT_EQ(sDup.progress().processedUpToIndex, 0);
        EXPECT_EQ(sDup.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);

        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin2 = s2.finalizeAndVerify();
        ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
        std::vector<float> mid2;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid2));
        EXPECT_NEAR(amplitudeRatio(mid2, baseMid), 1.0, 1e-3);
    }

    // 1e) Legal empty slabs [] BEFORE any work started (processedUpToIndex == 0) remains LoadedValid!
    {
        QTemporaryDir outPreStart;
        ASSERT_TRUE(outPreStart.isValid());
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s1;
        ASSERT_TRUE(s1.open(src, roi, makeCbctOpts(outPreStart.path(), QStringLiteral("cbct_prestart")), &err)) << err.toStdString();
        s1.requestPause(QStringLiteral("Pause before any batch"));
        const auto st1 = s1.stepIncremental();
        ASSERT_TRUE(st1.ok);
        EXPECT_EQ(st1.state, SessionRunState::Paused);
        EXPECT_TRUE(s1.pauseStatus().checkpointPersisted);
        const QString jsonPath = QDir(s1.pauseStatus().taskCheckpointDir).filePath(QStringLiteral("checkpoint.json"));
        const QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jsonPath)).object();
        EXPECT_EQ(obj.value(QStringLiteral("processedUpToIndex")).toInt(-1), 0);
        EXPECT_TRUE(obj.value(QStringLiteral("slabs")).toArray().isEmpty());

        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src, roi, makeCbctOpts(outPreStart.path(), QStringLiteral("cbct_prestart")), &err)) << err.toStdString();
        EXPECT_TRUE(s2.pauseStatus().checkpointPersisted);
        EXPECT_TRUE(s2.pauseStatus().checkpointError.isEmpty());
    }

    // 1f) Fault #3a: Regular file ".recon_checkpoints" blocks dir creation -> MUST NOT report Paused / ok=true!
    {
        QTemporaryDir outBlock;
        ASSERT_TRUE(outBlock.isValid());
        writeBytesChecked(QDir(outBlock.path()).filePath(QStringLiteral(".recon_checkpoints")), QByteArray("blocker"));
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, makeCbctOpts(outBlock.path(), QStringLiteral("cbct_ck_file_block")), &err)) << err.toStdString();
        s.requestPause(QStringLiteral("Preempt with blocked checkpoint dir"));
        const auto st = s.stepIncremental();
        EXPECT_FALSE(st.ok);
        EXPECT_EQ(st.state, SessionRunState::Failed);
        EXPECT_NE(s.state(), SessionRunState::Paused);
        EXPECT_FALSE(st.errorText.isEmpty());
        EXPECT_FALSE(s.pauseStatus().paused);
        EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);
        EXPECT_FALSE(s.pauseStatus().checkpointPersisted);
        EXPECT_FALSE(s.pauseStatus().checkpointError.isEmpty());
    }

    // 1g) Fault #3b: Pre-create directory at checkpoint.json path -> forces QSaveFile::commit() failure!
    {
        QTemporaryDir outCommitFail;
        ASSERT_TRUE(outCommitFail.isValid());
        const auto opts = makeCbctOpts(outCommitFail.path(), QStringLiteral("cbct_commit_fail"));
        const QString ckDir = resolveTaskCheckpointDir(opts, QStringLiteral("cbct_multislab_ck"));
        ASSERT_TRUE(QDir().mkpath(QDir(ckDir).filePath(QStringLiteral("checkpoint.json"))));

        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
        s.requestPause(QStringLiteral("Preempt with commit failure"));
        const auto st = s.stepIncremental();
        EXPECT_FALSE(st.ok);
        EXPECT_EQ(st.state, SessionRunState::Failed);
        EXPECT_FALSE(st.errorText.isEmpty());
        EXPECT_FALSE(s.pauseStatus().paused);
        EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);
        EXPECT_FALSE(s.pauseStatus().checkpointPersisted);
        EXPECT_FALSE(s.pauseStatus().checkpointError.isEmpty());
    }

    // ------------------------------------------------------------------------
    // 2) TX-Offset CBCT multi-slab normal recovery + truncated slab + missing slab
    // ------------------------------------------------------------------------
    {
        ReconGeometry gTx = g;
        gTx.detCols = 80;
        gTx.uCorPx = 39.5;
        gTx.txOffset.enabled = true;
        gTx.txOffset.txCenterMm = 120.0;
        gTx.txOffset.txActualMm = 130.0;
        gTx.txOffset.txSignToDetectorU = 1;
        gTx.offsetScan = true;
        const ReconRoiBox txRoi{-18.0, 18.0, -18.0, 18.0, -9.0, 9.0}; // 36 slices -> 32 + 4 resident slabs on CpuOnly
        const int txNx = txRoi.nx(gTx.voxelWidthMm), txNy = txRoi.ny(gTx.voxelWidthMm), txNz = txRoi.nz(gTx.voxelHeightMm);
        const std::vector<float> txPh = makeCylinderPinPhantom(txNx, txNy, txNz, txRoi.xMinMm, txRoi.yMinMm, txRoi.zMinMm,
                                                               gTx.voxelWidthMm, gTx.voxelHeightMm, 15.0, 5.0, -3.5);
        const ForwardProjectResult txFp = cpuLeap.forwardProjectVolume(gTx, txRoi, txPh, HardwareProfile::CpuOnly);
        ASSERT_TRUE(txFp.ok) << txFp.errorText.toStdString();
        const std::size_t txFrameN = static_cast<std::size_t>(gTx.detRows) * gTx.detCols;

        QTemporaryDir dirTx, outTxBase, outTxNorm, outTxTrunc, outTxMiss;
        ASSERT_TRUE(dirTx.isValid() && outTxBase.isValid() && outTxNorm.isValid() && outTxTrunc.isValid() && outTxMiss.isValid());
        SessionWriterHelper wTx{dirTx.path()};
        wTx.writeSessionJson(buildCbctSessionJson(QStringLiteral("tx_multislab_ck"), gTx, 60, 60, 360.0));
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(txFp.projections.begin() + static_cast<std::size_t>(i) * txFrameN,
                                 txFp.projections.begin() + static_cast<std::size_t>(i + 1) * txFrameN);
            wTx.appendProjectionFloat32Raw(i + 1, f, gTx.detCols, gTx.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
        }
        wTx.writeFinalJson(QStringLiteral("Completed"), 60, true);

        std::vector<float> txBaseMid;
        QByteArray txBaseTiff;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirTx.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, txRoi, makeCbctOpts(outTxBase.path(), QStringLiteral("tx_base")), &err)) << err.toStdString();
            ASSERT_GE(sB.progress().totalSlabs, 2);
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_TRUE(sB.copySliceFloat32(txNz / 2, &txBaseMid));
            txBaseTiff = readFileBytes(sliceTiffPath(outTxBase.path(), makeCbctOpts(outTxBase.path(), QStringLiteral("tx_base")), txNz / 2));
            ASSERT_FALSE(txBaseTiff.isEmpty());
        }

        auto pauseTxAt60 = [&](const QString &oDir, const QString &tid, QString *ckOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirTx.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, makeCbctOpts(oDir, tid), &err)) << err.toStdString();
            ASSERT_GE(s.progress().totalSlabs, 2);
            ASSERT_TRUE(s.stepIncremental().ok);
            s.requestPause(QStringLiteral("TX pause"));
            const auto stP = s.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            *ckOut = s.pauseStatus().taskCheckpointDir;
            ASSERT_TRUE(QFileInfo::exists(QDir(*ckOut).filePath(QStringLiteral("slab_0.bin"))));
            ASSERT_TRUE(QFileInfo::exists(QDir(*ckOut).filePath(QStringLiteral("slab_1.bin"))));
        };

        // TX normal recovery + u16 TIFF match
        QString ckTxNorm;
        pauseTxAt60(outTxNorm.path(), QStringLiteral("tx_norm"), &ckTxNorm);
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirTx.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, makeCbctOpts(outTxNorm.path(), QStringLiteral("tx_norm")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().processedUpToIndex, 60);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(txNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, txBaseMid), 1.0, 1e-3);
            EXPECT_EQ(readFileBytes(sliceTiffPath(outTxNorm.path(), makeCbctOpts(outTxNorm.path(), QStringLiteral("tx_norm")), txNz / 2)), txBaseTiff);
        }

        // TX truncated slab_1.bin -> no 2x double accumulation
        QString ckTxTrunc;
        pauseTxAt60(outTxTrunc.path(), QStringLiteral("tx_trunc"), &ckTxTrunc);
        {
            QFile s1(QDir(ckTxTrunc).filePath(QStringLiteral("slab_1.bin")));
            ASSERT_TRUE(s1.open(QIODevice::WriteOnly | QIODevice::Truncate));
            s1.close();
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirTx.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, makeCbctOpts(outTxTrunc.path(), QStringLiteral("tx_trunc")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().processedUpToIndex, 0);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(txNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, txBaseMid), 1.0, 1e-3);
        }

        // TX missing slab_1 in checkpoint.json -> no 0x zero volume
        QString ckTxMiss;
        pauseTxAt60(outTxMiss.path(), QStringLiteral("tx_miss"), &ckTxMiss);
        {
            const QString jp = QDir(ckTxMiss).filePath(QStringLiteral("checkpoint.json"));
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("slabs"), QJsonArray{obj.value(QStringLiteral("slabs")).toArray()[0]});
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirTx.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, makeCbctOpts(outTxMiss.path(), QStringLiteral("tx_miss")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().processedUpToIndex, 0);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(txNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, txBaseMid), 1.0, 1e-3);
        }
    }

    // ------------------------------------------------------------------------
    // 3) Helical multi-slab (>= 2 slabs) normal recovery + u16 TIFF + trunc/empty/missing/write-fail
    // ------------------------------------------------------------------------
    {
        const int hViews = 36;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 2.0;
        hp.rebinRows = 32;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 16.0};
        const double hVoxelMm = hp.pixelSizeMm / (hp.sddMm / hp.sodMm); // 0.5 mm -> 32x32x16
        const int hNx = hRoi.nx(hVoxelMm), hNy = hRoi.ny(hVoxelMm), hNz = hRoi.nz(hVoxelMm);
        ASSERT_EQ(hNz, 16);
        const std::uint64_t hCap = static_cast<std::uint64_t>(hNx) * static_cast<std::uint64_t>(hNy) * sizeof(float) * 8ULL; // 2 slabs of 8 slices

        QTemporaryDir dirH, outHBase, outHNorm, outHTrunc, outHEmpty, outHBlock;
        ASSERT_TRUE(dirH.isValid() && outHBase.isValid() && outHNorm.isValid() && outHTrunc.isValid() && outHEmpty.isValid() && outHBlock.isValid());
        SessionWriterHelper wh{dirH.path()};
        QJsonObject hsj;
        hsj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        hsj.insert(QStringLiteral("schemaVersion"), 1);
        hsj.insert(QStringLiteral("runId"), QStringLiteral("helical_multislab_ck"));
        hsj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        hsj.insert(QStringLiteral("plannedTrajectory"),
                   QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                               {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                               {QStringLiteral("plannedStartAngleDeg"), 0.0},
                               {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                               {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                               {QStringLiteral("helical"),
                                QJsonObject{{QStringLiteral("enabled"), true},
                                            {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                            {QStringLiteral("plannedTurns"), hp.turns},
                                            {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                            {QStringLiteral("szOriginMm"), 100.0},
                                            {QStringLiteral("dzOriginMm"), 105.0},
                                            {QStringLiteral("szToObjectZSign"), 1}}}});
        hsj.insert(QStringLiteral("geometry"),
                   QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("h-ck-v1")},
                               {QStringLiteral("sodMm"), hp.sodMm},
                               {QStringLiteral("sddMm"), hp.sddMm},
                               {QStringLiteral("detector"),
                                QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                            {QStringLiteral("modeId"), QStringLiteral("M0")},
                                            {QStringLiteral("binX"), 1},
                                            {QStringLiteral("binY"), 1},
                                            {QStringLiteral("rawWidth"), hp.detCols},
                                            {QStringLiteral("rawHeight"), hp.detRows},
                                            {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                            {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                            {QStringLiteral("clockwiseDegrees"), 0},
                                            {QStringLiteral("flipX"), false},
                                            {QStringLiteral("flipY"), false},
                                            {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                            {QStringLiteral("corResidualPx"), 0.0}}}});
        hsj.insert(QStringLiteral("intensity"),
                   QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                               {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                               {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                               {QStringLiteral("endianness"), QStringLiteral("Little")},
                               {QStringLiteral("headerBytes"), 0},
                               {QStringLiteral("validBits"), 32}});
        wh.writeSessionJson(hsj);

        // Non-uniform synthetic projection with a sharp vertical stripe so Katsevich slice has non-zero energy
        std::vector<float> hProj(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.05f);
        for (int r = 4; r < hp.detRows - 4; ++r) {
            for (int c = 18; c < 30; ++c) {
                hProj[static_cast<std::size_t>(r) * hp.detCols + c] = 0.65f;
            }
        }
        for (int i = 0; i < hViews; ++i) {
            const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
            const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
            wh.appendProjectionFloat32Raw(i + 1, hProj, hp.detCols, hp.detRows, ang,
                                          100.0 + i * dzF, 105.0 + i * dzF, 120.0);
        }
        wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);

        auto makeHOpts = [&](const QString &oDir, const QString &tid) {
            IncrementalSessionOptions o;
            o.exportOpts.outputDir = oDir;
            o.exportOpts.bitDepth = OutputBitDepth::UInt16;
            o.taskId = tid;
            o.maxResidentVolumeBytesOverride = hCap;
            return o;
        };

        std::vector<float> hBaseMid;
        QByteArray hBaseTiff;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, hRoi, makeHOpts(outHBase.path(), QStringLiteral("h_base")), &err)) << err.toStdString();
            ASSERT_EQ(sB.progress().totalSlabs, 2);
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_TRUE(sB.copySliceFloat32(hNz / 2, &hBaseMid));
            hBaseTiff = readFileBytes(sliceTiffPath(outHBase.path(), makeHOpts(outHBase.path(), QStringLiteral("h_base")), hNz / 2));
            ASSERT_FALSE(hBaseTiff.isEmpty());
        }

        auto pauseHelicalDone = [&](const QString &oDir, const QString &tid, QString *ckOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(oDir, tid), &err)) << err.toStdString();
            ASSERT_EQ(s.progress().totalSlabs, 2);
            ASSERT_TRUE(s.stepIncremental().ok);
            ASSERT_EQ(s.progress().completedSlabs, 2);
            s.requestPause(QStringLiteral("Helical pause"));
            const auto stP = s.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            EXPECT_TRUE(s.pauseStatus().checkpointPersisted);
            *ckOut = s.pauseStatus().taskCheckpointDir;
            ASSERT_TRUE(QFileInfo::exists(QDir(*ckOut).filePath(QStringLiteral("slab_0.bin"))));
            ASSERT_TRUE(QFileInfo::exists(QDir(*ckOut).filePath(QStringLiteral("slab_1.bin"))));
        };

        // 3a) Helical normal recovery + u16 TIFF match
        QString ckHN;
        pauseHelicalDone(outHNorm.path(), QStringLiteral("h_norm"), &ckHN);
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(outHNorm.path(), QStringLiteral("h_norm")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().completedSlabs, 2);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(hNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, hBaseMid), 1.0, 1e-4);
            EXPECT_EQ(readFileBytes(sliceTiffPath(outHNorm.path(), makeHOpts(outHNorm.path(), QStringLiteral("h_norm")), hNz / 2)), hBaseTiff);
        }

        // 3b) Helical truncated slab_1.bin -> atomic rollback (slab_0 NOT left marked completed!) & exact recompute
        QString ckHT;
        pauseHelicalDone(outHTrunc.path(), QStringLiteral("h_trunc"), &ckHT);
        {
            QFile s1(QDir(ckHT).filePath(QStringLiteral("slab_1.bin")));
            ASSERT_TRUE(s1.open(QIODevice::WriteOnly | QIODevice::Truncate));
            s1.close();
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(outHTrunc.path(), QStringLiteral("h_trunc")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().completedSlabs, 0);
            EXPECT_EQ(s.progress().processedUpToIndex, 0);
            EXPECT_EQ(s.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(hNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, hBaseMid), 1.0, 1e-4);
            EXPECT_EQ(readFileBytes(sliceTiffPath(outHTrunc.path(), makeHOpts(outHTrunc.path(), QStringLiteral("h_trunc")), hNz / 2)), hBaseTiff);
        }

        // 3c) Helical empty slabs [] -> rejected & recomputed cleanly
        QString ckHE;
        pauseHelicalDone(outHEmpty.path(), QStringLiteral("h_empty"), &ckHE);
        {
            const QString jp = QDir(ckHE).filePath(QStringLiteral("checkpoint.json"));
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("slabs"), QJsonArray{});
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(outHEmpty.path(), QStringLiteral("h_empty")), &err)) << err.toStdString();
            EXPECT_EQ(s.progress().completedSlabs, 0);
            EXPECT_EQ(s.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(hNz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, hBaseMid), 1.0, 1e-4);
        }

        // 3d) Helical .recon_checkpoints file conflict -> pause fails loudly, never reports Paused!
        {
            writeBytesChecked(QDir(outHBlock.path()).filePath(QStringLiteral(".recon_checkpoints")), QByteArray("blocker"));
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(outHBlock.path(), QStringLiteral("h_block")), &err)) << err.toStdString();
            s.requestPause(QStringLiteral("Helical blocked pause"));
            const auto st = s.stepIncremental();
            EXPECT_FALSE(st.ok);
            EXPECT_EQ(st.state, SessionRunState::Failed);
            EXPECT_FALSE(st.errorText.isEmpty());
            EXPECT_FALSE(s.pauseStatus().paused);
            EXPECT_TRUE(s.pauseStatus().gpuResourcesReleased);
            EXPECT_FALSE(s.pauseStatus().checkpointPersisted);
            EXPECT_FALSE(s.pauseStatus().checkpointError.isEmpty());
        }
    }
}

TEST(CtReconStreaming, CheckpointProgressPhaseContradictionsAndFinalExportTamper) {
    auto readFileBytes = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto amplitudeRatio = [](const std::vector<float> &x, const std::vector<float> &b) -> double {
        double dotXB = 0.0, dotBB = 0.0;
        const std::size_t n = std::min(x.size(), b.size());
        for (std::size_t i = 0; i < n; ++i) {
            dotXB += static_cast<double>(x[i]) * static_cast<double>(b[i]);
            dotBB += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        }
        return (dotBB > 1e-12) ? (dotXB / dotBB) : 0.0;
    };

    // Same 60-frame, 36-slice, >=2-slab CBCT fixture + 16-slice 2-slab Helical fixture:
    // Verifies:
    //  1) Zero-progress (processedUpToIndex=0) + non-empty slabs contradiction -> CorruptFallback (NO 2.0x!)
    //  2) exportedSliceCount vs parkedPhase contradiction (exportedSliceCount=36 under IncrementalBatch,
    //     or exportedSliceCount >= totalNz under FinalExport, or missing slices under FinalExport) -> never skips!
    //  3) Real FinalExport pause followed by removing OR 1-byte truncating an already-written u16 TIFF ->
    //     detects & cleanly re-exports missing/corrupt slice from verified volume; all slices verified before publish!
    //  4) Helical shares exact same checkpoint consistency & FinalExport tamper protections.
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 48;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 23.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-16.0, 16.0, -16.0, 16.0, -9.0, 9.0}; // 64x64x36 -> >=2 slabs on CpuOnly
    const int nx = roi.nx(g.voxelWidthMm);
    const int ny = roi.ny(g.voxelWidthMm);
    const int nz = roi.nz(g.voxelHeightMm);
    ASSERT_EQ(nz, 36);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 12.0, 5.0, -3.0);

    LeapReconBackend cpuLeap;
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    QTemporaryDir dirCbct, outBase;
    ASSERT_TRUE(dirCbct.isValid() && outBase.isValid());
    SessionWriterHelper wCbct{dirCbct.path()};
    wCbct.writeSessionJson(buildCbctSessionJson(QStringLiteral("cbct_p1_consist"), g, 60, 60, 360.0));
    for (int i = 0; i < 60; ++i) {
        std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                             fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
        wCbct.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
    }
    wCbct.writeFinalJson(QStringLiteral("Completed"), 60, true);

    auto makeCbctOpts = [&](const QString &outDir, const QString &tid) {
        IncrementalSessionOptions o;
        o.exportOpts.outputDir = outDir;
        o.exportOpts.bitDepth = OutputBitDepth::UInt16;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.taskId = tid;
        o.maxViewsPerIncrementalUnit = 10;
        return o;
    };

    QString err;
    std::vector<float> baseMid;
    QByteArray baseSlice0Tiff, baseMidTiff;
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(outBase.path(), QStringLiteral("cbct_p1_base"));
        LeapIncrementalReconSession sB;
        ASSERT_TRUE(sB.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_GE(sB.progress().totalSlabs, 2);
        ASSERT_TRUE(sB.stepIncremental().ok);
        const auto fin = sB.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        ASSERT_TRUE(sB.copySliceFloat32(nz / 2, &baseMid));
        baseSlice0Tiff = readFileBytes(sessionSliceTiffPath(outBase.path(), opts.exportOpts.filePrefix, 0));
        baseMidTiff = readFileBytes(sessionSliceTiffPath(outBase.path(), opts.exportOpts.filePrefix, nz / 2));
        ASSERT_FALSE(baseSlice0Tiff.isEmpty());
        ASSERT_FALSE(baseMidTiff.isEmpty());
    }

    auto pauseCbctAt60 = [&](const QString &outDir, const QString &tid, QString *outCkDir) {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, makeCbctOpts(outDir, tid), &err)) << err.toStdString();
        ASSERT_GE(s.progress().totalSlabs, 2);
        ASSERT_TRUE(s.stepIncremental().ok);
        ASSERT_EQ(s.progress().processedUpToIndex, 60);
        s.requestPause(QStringLiteral("Pause after 60 views"));
        const auto stP = s.stepIncremental();
        ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
        *outCkDir = s.pauseStatus().taskCheckpointDir;
        ASSERT_TRUE(QFileInfo::exists(QDir(*outCkDir).filePath(QStringLiteral("slab_0.bin"))));
        ASSERT_TRUE(QFileInfo::exists(QDir(*outCkDir).filePath(QStringLiteral("slab_1.bin"))));
    };

    // 1a) P1 #1 repro: keep all 60-frame slabs, set processedUpToIndex=0 & reusableOfficialViewsCommitted=0 -> NO 2.0x!
    for (int flipLayoutCompleted = 0; flipLayoutCompleted <= 1; ++flipLayoutCompleted) {
        QTemporaryDir outZero;
        ASSERT_TRUE(outZero.isValid());
        const QString tid = QStringLiteral("cbct_zero_prog_%1").arg(flipLayoutCompleted);
        QString ckDir;
        pauseCbctAt60(outZero.path(), tid, &ckDir);

        const QString jp = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
        obj.insert(QStringLiteral("processedUpToIndex"), 0);
        obj.insert(QStringLiteral("reusableOfficialViewsCommitted"), 0);
        if (flipLayoutCompleted == 1) {
            QJsonObject vl = obj.value(QStringLiteral("volumeLayout")).toObject();
            QJsonArray sl = vl.value(QStringLiteral("slabLayout")).toArray();
            for (int i = 0; i < sl.size(); ++i) {
                QJsonObject se = sl[i].toObject();
                se.insert(QStringLiteral("completed"), false);
                sl[i] = se;
            }
            vl.insert(QStringLiteral("slabLayout"), sl);
            obj.insert(QStringLiteral("volumeLayout"), vl);
        }
        writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(outZero.path(), tid);
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        EXPECT_FALSE(s2.pauseStatus().checkpointPersisted);
        EXPECT_FALSE(s2.pauseStatus().checkpointError.isEmpty());
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        std::vector<float> mid;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid));
        EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-3);
        EXPECT_LT(compareVolumes(mid, baseMid).relL2, 1e-4);
        EXPECT_TRUE(verifyExportedSliceFiles(outZero.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, nz));
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outZero.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff);
    }

    // 2a) P1 #2 repro: exportedSliceCount=36 while parkedPhase="IncrementalBatch" and outputDir has NO TIFFs!
    {
        QTemporaryDir outFakeExp;
        ASSERT_TRUE(outFakeExp.isValid());
        const QString tid = QStringLiteral("cbct_fake_export_inc");
        QString ckDir;
        pauseCbctAt60(outFakeExp.path(), tid, &ckDir);

        const QString jp = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
        ASSERT_EQ(obj.value(QStringLiteral("parkedPhase")).toString(), QStringLiteral("IncrementalBatch"));
        obj.insert(QStringLiteral("exportedSliceCount"), nz);
        writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(outFakeExp.path(), tid);
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        EXPECT_FALSE(s2.pauseStatus().checkpointPersisted);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        EXPECT_TRUE(verifyExportedSliceFiles(outFakeExp.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, nz));
        std::vector<float> mid;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid));
        EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-3);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outFakeExp.path(), opts.exportOpts.filePrefix, 0)), baseSlice0Tiff);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outFakeExp.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff);
    }

    // 2b) Forged parkedPhase="FinalExport" + exportedSliceCount=12 (< totalNz) with empty outputDir ->
    //     v2 state-slab binding rejects forged checkpoint -> clean FromStart recompute & exports all 36 valid TIFFs!
    {
        QTemporaryDir outFakeFin;
        ASSERT_TRUE(outFakeFin.isValid());
        const QString tid = QStringLiteral("cbct_fake_final_missing_tiffs");
        QString ckDir;
        pauseCbctAt60(outFakeFin.path(), tid, &ckDir);

        const QString jp = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
        obj.insert(QStringLiteral("parkedPhase"), QStringLiteral("FinalExport"));
        obj.insert(QStringLiteral("completedSlabs"), obj.value(QStringLiteral("volumeLayout")).toObject().value(QStringLiteral("totalSlabs")).toInt());
        obj.insert(QStringLiteral("exportedSliceCount"), 12);
        obj.insert(QStringLiteral("exportFloatMin"), -0.05);
        obj.insert(QStringLiteral("exportFloatMax"), 0.5);
        writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(outFakeFin.path(), tid);
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().processedUpToIndex, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        EXPECT_FALSE(s2.pauseStatus().checkpointPersisted);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        EXPECT_TRUE(verifyExportedSliceFiles(outFakeFin.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, nz));
        std::vector<float> mid;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid));
        EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-4);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outFakeFin.path(), opts.exportOpts.filePrefix, 0)), baseSlice0Tiff);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outFakeFin.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff);
    }

    // 3) REAL FinalExport pause (0 < exportedSlices < 36, slice__0000.tif on disk) followed by:
    //    (a) REMOVING slice__0000.tif, AND
    //    (b) 1-byte TRUNCATING slice__0000.tif!
    auto runRealFinalExportPauseAndTamper = [&](bool removeFile) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        const QString tid = removeFile ? QStringLiteral("cbct_real_fin_remove") : QStringLiteral("cbct_real_fin_trunc");
        const auto opts = makeCbctOpts(outDir.path(), tid);
        const QString slice0Path = sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, 0);

        bool capturedRealPause = false;
        int pausedSlices = 0;
        for (int attempt = 0; attempt < 4 && !capturedRealPause; ++attempt) {
            // Clean outputDir between attempts if a fast disk completed before watcher fired
            if (attempt > 0) {
                QDir(outDir.path()).removeRecursively();
                QDir().mkpath(outDir.path());
            }
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirCbct.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);

            std::atomic<bool> finDone{false};
            std::thread watcher([&]() {
                while (!finDone.load(std::memory_order_acquire)) {
                    if (QFileInfo::exists(slice0Path)) {
                        s.requestPause(QStringLiteral("Real FinalExport cooperative pause after slice 0"));
                        return;
                    }
                    std::this_thread::yield();
                }
            });
            const auto finP = s.finalizeAndVerify();
            finDone.store(true, std::memory_order_release);
            watcher.join();

            if (finP.state == SessionRunState::Paused &&
                s.pauseStatus().parkedPhase == SessionExecutionPhase::FinalExport &&
                finP.exportedSlices > 0 && finP.exportedSlices < nz) {
                ASSERT_TRUE(finP.ok && !finP.publishable);
                ASSERT_TRUE(s.pauseStatus().checkpointPersisted);
                ASSERT_TRUE(QFileInfo::exists(slice0Path));
                capturedRealPause = true;
                pausedSlices = finP.exportedSlices;
            }
        }
        ASSERT_TRUE(capturedRealPause) << "Failed to capture real mid-FinalExport pause";
        ASSERT_GT(pausedSlices, 0);
        ASSERT_LT(pausedSlices, nz);

        if (removeFile) {
            ASSERT_TRUE(QFile::remove(slice0Path));
            ASSERT_FALSE(QFileInfo::exists(slice0Path));
        } else {
            const qint64 origSize = QFileInfo(slice0Path).size();
            ASSERT_GT(origSize, 64);
            QFile tf(slice0Path);
            ASSERT_TRUE(tf.open(QIODevice::ReadWrite));
            ASSERT_TRUE(tf.resize(origSize - 1)); // Exact 1-byte truncation!
            tf.close();
            EXPECT_FALSE(verifyExportedSliceFiles(outDir.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, 1));
        }

        // Destroyed old session -> reopen -> finalizeAndVerify MUST detect missing/truncated TIFF and cleanly re-export!
        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirCbct.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
        const auto fin2 = s2.finalizeAndVerify();
        ASSERT_TRUE(fin2.ok && fin2.publishable) << fin2.errorText.toStdString();
        ASSERT_EQ(fin2.exportedSlices, nz);
        EXPECT_TRUE(verifyExportedSliceFiles(outDir.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, nz));
        EXPECT_EQ(readFileBytes(slice0Path), baseSlice0Tiff);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff);
    };
    runRealFinalExportPauseAndTamper(/*removeFile=*/true);
    runRealFinalExportPauseAndTamper(/*removeFile=*/false);

    // 4) Helical shared checkpoint consistency: zero-progress + non-empty slabs, exportedSliceCount under HelicalSlab,
    //    AND real Helical FinalExport pause + removed u16 TIFF recovery!
    {
        const int hViews = 36;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 2.0;
        hp.rebinRows = 32;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 16.0};
        const double hVoxelMm = hp.pixelSizeMm / (hp.sddMm / hp.sodMm);
        const int hNx = hRoi.nx(hVoxelMm), hNy = hRoi.ny(hVoxelMm), hNz = hRoi.nz(hVoxelMm);
        ASSERT_EQ(hNz, 16);
        const std::uint64_t hCap = static_cast<std::uint64_t>(hNx) * static_cast<std::uint64_t>(hNy) * sizeof(float) * 8ULL;

        QTemporaryDir dirH, outHBase, outHZero, outHExp;
        ASSERT_TRUE(dirH.isValid() && outHBase.isValid() && outHZero.isValid() && outHExp.isValid());
        SessionWriterHelper wh{dirH.path()};
        QJsonObject hsj;
        hsj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        hsj.insert(QStringLiteral("schemaVersion"), 1);
        hsj.insert(QStringLiteral("runId"), QStringLiteral("helical_p1_consist"));
        hsj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        hsj.insert(QStringLiteral("plannedTrajectory"),
                   QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                               {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                               {QStringLiteral("plannedStartAngleDeg"), 0.0},
                               {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                               {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                               {QStringLiteral("helical"),
                                QJsonObject{{QStringLiteral("enabled"), true},
                                            {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                            {QStringLiteral("plannedTurns"), hp.turns},
                                            {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                            {QStringLiteral("szOriginMm"), 100.0},
                                            {QStringLiteral("dzOriginMm"), 105.0},
                                            {QStringLiteral("szToObjectZSign"), 1}}}});
        hsj.insert(QStringLiteral("geometry"),
                   QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("h-p1-v1")},
                               {QStringLiteral("sodMm"), hp.sodMm},
                               {QStringLiteral("sddMm"), hp.sddMm},
                               {QStringLiteral("detector"),
                                QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                            {QStringLiteral("modeId"), QStringLiteral("M0")},
                                            {QStringLiteral("binX"), 1},
                                            {QStringLiteral("binY"), 1},
                                            {QStringLiteral("rawWidth"), hp.detCols},
                                            {QStringLiteral("rawHeight"), hp.detRows},
                                            {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                            {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                            {QStringLiteral("clockwiseDegrees"), 0},
                                            {QStringLiteral("flipX"), false},
                                            {QStringLiteral("flipY"), false},
                                            {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                            {QStringLiteral("corResidualPx"), 0.0}}}});
        hsj.insert(QStringLiteral("intensity"),
                   QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                               {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                               {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                               {QStringLiteral("endianness"), QStringLiteral("Little")},
                               {QStringLiteral("headerBytes"), 0},
                               {QStringLiteral("validBits"), 32}});
        wh.writeSessionJson(hsj);

        std::vector<float> hProj(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.05f);
        for (int r = 4; r < hp.detRows - 4; ++r) {
            for (int c = 18; c < 30; ++c) hProj[static_cast<std::size_t>(r) * hp.detCols + c] = 0.65f;
        }
        for (int i = 0; i < hViews; ++i) {
            const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
            const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
            wh.appendProjectionFloat32Raw(i + 1, hProj, hp.detCols, hp.detRows, ang,
                                          100.0 + i * dzF, 105.0 + i * dzF, 120.0);
        }
        wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);

        auto makeHOpts = [&](const QString &oDir, const QString &tid) {
            IncrementalSessionOptions o;
            o.exportOpts.outputDir = oDir;
            o.exportOpts.bitDepth = OutputBitDepth::UInt16;
            o.taskId = tid;
            o.maxResidentVolumeBytesOverride = hCap;
            return o;
        };

        std::vector<float> hBaseMid;
        QByteArray hBaseSlice0;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHBase.path(), QStringLiteral("h_p1_base"));
            HelicalIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, hRoi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_TRUE(sB.copySliceFloat32(hNz / 2, &hBaseMid));
            hBaseSlice0 = readFileBytes(sessionSliceTiffPath(outHBase.path(), opts.exportOpts.filePrefix, 0));
            ASSERT_FALSE(hBaseSlice0.isEmpty());
        }

        auto pauseHelical = [&](const QString &oDir, const QString &tid, QString *ckOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, makeHOpts(oDir, tid), &err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);
            s.requestPause(QStringLiteral("Helical pause"));
            ASSERT_EQ(s.stepIncremental().state, SessionRunState::Paused);
            *ckOut = s.pauseStatus().taskCheckpointDir;
        };

        // 4a) Helical zero-progress + non-empty slabs -> CorruptFallback
        QString ckHZ;
        pauseHelical(outHZero.path(), QStringLiteral("h_p1_zero"), &ckHZ);
        {
            const QString jp = QDir(ckHZ).filePath(QStringLiteral("checkpoint.json"));
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("processedUpToIndex"), 0);
            obj.insert(QStringLiteral("completedSlabs"), 0);
            obj.insert(QStringLiteral("reusableOfficialSlabsCompleted"), 0);
            QJsonObject vl = obj.value(QStringLiteral("volumeLayout")).toObject();
            QJsonArray sl = vl.value(QStringLiteral("slabLayout")).toArray();
            for (int i = 0; i < sl.size(); ++i) {
                QJsonObject se = sl[i].toObject();
                se.insert(QStringLiteral("completed"), false);
                sl[i] = se;
            }
            vl.insert(QStringLiteral("slabLayout"), sl);
            obj.insert(QStringLiteral("volumeLayout"), vl);
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHZero.path(), QStringLiteral("h_p1_zero"));
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, opts, &err)) << err.toStdString();
            EXPECT_EQ(s.progress().completedSlabs, 0);
            EXPECT_EQ(s.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
            EXPECT_FALSE(s.pauseStatus().checkpointPersisted);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            EXPECT_TRUE(verifyExportedSliceFiles(outHZero.path(), opts.exportOpts.filePrefix, hNx, hNy, OutputBitDepth::UInt16, hNz));
        }

        // 4b) Helical exportedSliceCount=16 under parkedPhase="HelicalSlab" -> CorruptFallback & writes all 16 TIFFs
        QString ckHE;
        pauseHelical(outHExp.path(), QStringLiteral("h_p1_exp"), &ckHE);
        {
            const QString jp = QDir(ckHE).filePath(QStringLiteral("checkpoint.json"));
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("exportedSliceCount"), hNz);
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHExp.path(), QStringLiteral("h_p1_exp"));
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, opts, &err)) << err.toStdString();
            EXPECT_EQ(s.progress().completedSlabs, 0);
            EXPECT_EQ(s.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_EQ(fin.exportedSlices, hNz);
            EXPECT_TRUE(verifyExportedSliceFiles(outHExp.path(), opts.exportOpts.filePrefix, hNx, hNy, OutputBitDepth::UInt16, hNz));
            EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outHExp.path(), opts.exportOpts.filePrefix, 0)), hBaseSlice0);
        }
    }
}

TEST(CtReconStreaming, CheckpointPartialProgressBindingForwardBackwardUnchangedAndLegacy) {
    auto readFileBytes = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto amplitudeRatio = [](const std::vector<float> &x, const std::vector<float> &b) -> double {
        double dotXB = 0.0, dotBB = 0.0;
        const std::size_t n = std::min(x.size(), b.size());
        for (std::size_t i = 0; i < n; ++i) {
            dotXB += static_cast<double>(x[i]) * static_cast<double>(b[i]);
            dotBB += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        }
        return (dotBB > 1e-12) ? (dotXB / dotBB) : 0.0;
    };

    // Exact 60-view CBCT cylinder-with-pin phantom, CpuOnly, 10 views/batch, >=2 slabs (36 slices):
    // Tests:
    //  A) Unchanged partial progress (40 -> 40): resumes cleanly, matches full reference within 1 +/- 1e-4
    //  B) Partial progress backward (40 -> 20): rejected by atomic state-slab binding -> clean recompute (~1.0, NOT ~1.3315!)
    //  C) Partial progress forward (40 -> 50): rejected by atomic state-slab binding -> clean recompute (~1.0, NOT ~0.83!)
    //  D) Legacy checkpoint missing v2 binding evidence: rejected -> clean recompute (~1.0)
    //  E) Cross-progress slab file swap (slab_0 from progress=20 placed into progress=40 dir): rejected -> clean recompute (~1.0)
    //  F) Helical shared recovery layer: tampered metadata / missing v2 binding rejected -> clean recompute (~1.0)
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 80;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 39.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-16.0, 16.0, -16.0, 16.0, -9.0, 9.0}; // 64x64x36 -> >=2 slabs on CpuOnly
    const int nx = roi.nx(g.voxelWidthMm);
    const int ny = roi.ny(g.voxelWidthMm);
    const int nz = roi.nz(g.voxelHeightMm);
    ASSERT_EQ(nz, 36);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 12.0, 5.0, -3.0);

    LeapReconBackend cpuLeap;
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto makeCbctOpts = [&](const QString &outDir, const QString &tid) {
        IncrementalSessionOptions o;
        o.exportOpts.outputDir = outDir;
        o.exportOpts.bitDepth = OutputBitDepth::UInt16;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.taskId = tid;
        o.maxViewsPerIncrementalUnit = 10;
        return o;
    };

    // Uninterrupted 60-view full reference
    QTemporaryDir refSrcDir, refOutDir;
    ASSERT_TRUE(refSrcDir.isValid() && refOutDir.isValid());
    {
        SessionWriterHelper wRef{refSrcDir.path()};
        wRef.writeSessionJson(buildCbctSessionJson(QStringLiteral("cbct_part_bind"), g, 60, 60, 360.0));
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            wRef.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
        wRef.writeFinalJson(QStringLiteral("Completed"), 60, true);
    }

    QString err;
    std::vector<float> baseMid;
    QByteArray baseMidTiff;
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(refSrcDir.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(refOutDir.path(), QStringLiteral("cbct_part_ref"));
        LeapIncrementalReconSession sRef;
        ASSERT_TRUE(sRef.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_GE(sRef.progress().totalSlabs, 2);
        ASSERT_TRUE(sRef.stepIncremental().ok);
        const auto fin = sRef.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        ASSERT_TRUE(sRef.copySliceFloat32(nz / 2, &baseMid));
        baseMidTiff = readFileBytes(sessionSliceTiffPath(refOutDir.path(), opts.exportOpts.filePrefix, nz / 2));
        ASSERT_FALSE(baseMidTiff.isEmpty());
    }

    enum class MutateMode { Unchanged, BackwardTo20, ForwardTo50, StripLegacyBinding, SwapOlderSlab0 };
    auto runPartialCase = [&](MutateMode mode, const QString &tag) {
        QTemporaryDir srcDir, outDir;
        ASSERT_TRUE(srcDir.isValid() && outDir.isValid());
        SessionWriterHelper w{srcDir.path()};
        w.writeSessionJson(buildCbctSessionJson(QStringLiteral("cbct_part_bind"), g, 60, 60, 360.0));
        auto appendRange = [&](int lo0, int hi0Exclusive) {
            for (int i = lo0; i < hi0Exclusive; ++i) {
                std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                     fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
                w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
            }
        };

        const auto opts = makeCbctOpts(outDir.path(), tag);
        QString ckDir;
        QByteArray slab0At20;

        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(srcDir.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(src, roi, opts, &err)) << err.toStdString();
            ASSERT_GE(s1.progress().totalSlabs, 2);

            if (mode == MutateMode::SwapOlderSlab0) {
                // First capture a valid slab_0.bin at progress=20
                appendRange(0, 21);
                const auto st20 = s1.stepIncremental();
                ASSERT_TRUE(st20.ok) << st20.errorText.toStdString();
                ASSERT_EQ(st20.progress.processedUpToIndex, 20);
                s1.requestPause(QStringLiteral("Capture slab_0 at 20"));
                ASSERT_EQ(s1.stepIncremental().state, SessionRunState::Paused);
                slab0At20 = readFileBytes(QDir(s1.pauseStatus().taskCheckpointDir).filePath(QStringLiteral("slab_0.bin")));
                ASSERT_FALSE(slab0At20.isEmpty());
                ASSERT_TRUE(s1.resumeFromPause(&err)) << err.toStdString();
                appendRange(21, 41);
            } else {
                appendRange(0, 41);
            }

            // Submit 41 views -> lookahead watermark stops cleanly at processedUpToIndex == 40
            const auto st40 = s1.stepIncremental();
            ASSERT_TRUE(st40.ok) << st40.errorText.toStdString();
            ASSERT_EQ(st40.progress.processedUpToIndex, 40);
            s1.requestPause(QStringLiteral("Pause at partial progress 40/60"));
            const auto stP = s1.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            ASSERT_TRUE(s1.pauseStatus().checkpointPersisted);
            ckDir = s1.pauseStatus().taskCheckpointDir;
        }

        const QString jp = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        if (mode == MutateMode::BackwardTo20) {
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("processedUpToIndex"), 20);
            obj.insert(QStringLiteral("reusableOfficialViewsCommitted"), 20);
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
        } else if (mode == MutateMode::ForwardTo50) {
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.insert(QStringLiteral("processedUpToIndex"), 50);
            obj.insert(QStringLiteral("reusableOfficialViewsCommitted"), 50);
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
        } else if (mode == MutateMode::StripLegacyBinding) {
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            obj.remove(QStringLiteral("bindingVersion"));
            obj.remove(QStringLiteral("stateDigestSha256"));
            obj.remove(QStringLiteral("checkpointSealSha256"));
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
        } else if (mode == MutateMode::SwapOlderSlab0) {
            const QString s0Path = QDir(ckDir).filePath(QStringLiteral("slab_0.bin"));
            writeBytesChecked(s0Path, slab0At20);
            QJsonObject obj = QJsonDocument::fromJson(readFileBytes(jp)).object();
            QJsonArray sArr = obj.value(QStringLiteral("slabs")).toArray();
            ASSERT_FALSE(sArr.isEmpty());
            QJsonObject s0 = sArr[0].toObject();
            s0.insert(QStringLiteral("sha256"), sha256Hex(slab0At20));
            sArr[0] = s0;
            obj.insert(QStringLiteral("slabs"), sArr);
            writeBytesChecked(jp, QJsonDocument(obj).toJson(QJsonDocument::Indented));
        }

        // Complete remaining 19 views (42..60) and seal final manifest
        appendRange(41, 60);
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);

        // Fresh process reopen -> step -> finalizeAndVerify
        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(srcDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();

        if (mode == MutateMode::Unchanged) {
            EXPECT_EQ(s2.progress().processedUpToIndex, 40) << tag.toStdString();
            EXPECT_TRUE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            EXPECT_TRUE(s2.pauseStatus().checkpointError.isEmpty()) << tag.toStdString();
        } else {
            EXPECT_EQ(s2.progress().processedUpToIndex, 0) << tag.toStdString();
            EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart) << tag.toStdString();
            EXPECT_FALSE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            EXPECT_FALSE(s2.pauseStatus().checkpointError.isEmpty()) << tag.toStdString();
        }

        const auto stEnd = s2.stepIncremental();
        ASSERT_TRUE(stEnd.ok) << tag.toStdString() << ": " << stEnd.errorText.toStdString();
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << tag.toStdString() << ": " << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz) << tag.toStdString();
        EXPECT_TRUE(verifyExportedSliceFiles(outDir.path(), opts.exportOpts.filePrefix, nx, ny, OutputBitDepth::UInt16, nz))
            << tag.toStdString();

        std::vector<float> mid;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid));
        EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-4) << tag.toStdString();
        EXPECT_LT(compareVolumes(mid, baseMid).relL2, 1e-4) << tag.toStdString();
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff)
            << tag.toStdString();
    };

    runPartialCase(MutateMode::Unchanged, QStringLiteral("cbct_part_unchanged_40"));
    runPartialCase(MutateMode::BackwardTo20, QStringLiteral("cbct_part_backward_40_to_20"));
    runPartialCase(MutateMode::ForwardTo50, QStringLiteral("cbct_part_forward_40_to_50"));
    runPartialCase(MutateMode::StripLegacyBinding, QStringLiteral("cbct_part_legacy_strip"));
    runPartialCase(MutateMode::SwapOlderSlab0, QStringLiteral("cbct_part_swap_slab0"));

    // Shared layer Helical check: stripping v2 binding or altering activeUCorPx/exportFloatMax triggers CorruptFallback
    {
        const int hViews = 36;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 2.0;
        hp.rebinRows = 32;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 16.0};
        const double hVoxelMm = hp.pixelSizeMm / (hp.sddMm / hp.sodMm);
        const int hNx = hRoi.nx(hVoxelMm), hNy = hRoi.ny(hVoxelMm), hNz = hRoi.nz(hVoxelMm);
        const std::uint64_t hCap = static_cast<std::uint64_t>(hNx) * static_cast<std::uint64_t>(hNy) * sizeof(float) * 8ULL;

        QTemporaryDir dirH, outHBase, outHMut;
        ASSERT_TRUE(dirH.isValid() && outHBase.isValid() && outHMut.isValid());
        SessionWriterHelper wh{dirH.path()};
        QJsonObject hsj;
        hsj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        hsj.insert(QStringLiteral("schemaVersion"), 1);
        hsj.insert(QStringLiteral("runId"), QStringLiteral("helical_bind_ck"));
        hsj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        hsj.insert(QStringLiteral("plannedTrajectory"),
                   QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                               {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                               {QStringLiteral("plannedStartAngleDeg"), 0.0},
                               {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                               {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                               {QStringLiteral("helical"),
                                QJsonObject{{QStringLiteral("enabled"), true},
                                            {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                            {QStringLiteral("plannedTurns"), hp.turns},
                                            {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                            {QStringLiteral("szOriginMm"), 100.0},
                                            {QStringLiteral("dzOriginMm"), 105.0},
                                            {QStringLiteral("szToObjectZSign"), 1}}}});
        hsj.insert(QStringLiteral("geometry"),
                   QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("h-bind-v1")},
                               {QStringLiteral("sodMm"), hp.sodMm},
                               {QStringLiteral("sddMm"), hp.sddMm},
                               {QStringLiteral("detector"),
                                QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                            {QStringLiteral("modeId"), QStringLiteral("M0")},
                                            {QStringLiteral("binX"), 1},
                                            {QStringLiteral("binY"), 1},
                                            {QStringLiteral("rawWidth"), hp.detCols},
                                            {QStringLiteral("rawHeight"), hp.detRows},
                                            {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                            {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                            {QStringLiteral("clockwiseDegrees"), 0},
                                            {QStringLiteral("flipX"), false},
                                            {QStringLiteral("flipY"), false},
                                            {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                            {QStringLiteral("corResidualPx"), 0.0}}}});
        hsj.insert(QStringLiteral("intensity"),
                   QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                               {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                               {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                               {QStringLiteral("endianness"), QStringLiteral("Little")},
                               {QStringLiteral("headerBytes"), 0},
                               {QStringLiteral("validBits"), 32}});
        wh.writeSessionJson(hsj);

        std::vector<float> hProj(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.05f);
        for (int r = 4; r < hp.detRows - 4; ++r) {
            for (int c = 18; c < 30; ++c) hProj[static_cast<std::size_t>(r) * hp.detCols + c] = 0.65f;
        }
        for (int i = 0; i < hViews; ++i) {
            const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
            const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
            wh.appendProjectionFloat32Raw(i + 1, hProj, hp.detCols, hp.detRows, ang,
                                          100.0 + i * dzF, 105.0 + i * dzF, 120.0);
        }
        wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);

        auto makeHOpts = [&](const QString &oDir, const QString &tid) {
            IncrementalSessionOptions o;
            o.exportOpts.outputDir = oDir;
            o.exportOpts.bitDepth = OutputBitDepth::UInt16;
            o.taskId = tid;
            o.maxResidentVolumeBytesOverride = hCap;
            return o;
        };

        std::vector<float> hBaseMid;
        QByteArray hBaseMidTiff;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHBase.path(), QStringLiteral("h_bind_ref"));
            HelicalIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, hRoi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_TRUE(sB.copySliceFloat32(hNz / 2, &hBaseMid));
            hBaseMidTiff = readFileBytes(sessionSliceTiffPath(outHBase.path(), opts.exportOpts.filePrefix, hNz / 2));
        }

        // Pause Helical after slab completion, then tamper exportFloatMax + activeUCorPx -> shared binding rejects!
        const auto mutOpts = makeHOpts(outHMut.path(), QStringLiteral("h_bind_mut"));
        QString ckH;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(src, hRoi, mutOpts, &err)) << err.toStdString();
            ASSERT_TRUE(s1.stepIncremental().ok);
            s1.requestPause(QStringLiteral("Helical bind pause"));
            ASSERT_EQ(s1.stepIncremental().state, SessionRunState::Paused);
            ckH = s1.pauseStatus().taskCheckpointDir;
        }
        const QString hJp = QDir(ckH).filePath(QStringLiteral("checkpoint.json"));
        QJsonObject hObj = QJsonDocument::fromJson(readFileBytes(hJp)).object();
        hObj.insert(QStringLiteral("activeUCorPx"), 25.0);
        writeBytesChecked(hJp, QJsonDocument(hObj).toJson(QJsonDocument::Indented));

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(dirH.path(), &err)) << err.toStdString();
        HelicalIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, hRoi, mutOpts, &err)) << err.toStdString();
        EXPECT_EQ(s2.progress().completedSlabs, 0);
        EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
        EXPECT_FALSE(s2.pauseStatus().checkpointPersisted);
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        std::vector<float> hMid;
        ASSERT_TRUE(s2.copySliceFloat32(hNz / 2, &hMid));
        EXPECT_NEAR(amplitudeRatio(hMid, hBaseMid), 1.0, 1e-4);
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outHMut.path(), mutOpts.exportOpts.filePrefix, hNz / 2)), hBaseMidTiff);
    }
}

TEST(CtReconStreaming, CheckpointConsumedPrefixVerificationCbctHelicalAndInProcessResume) {
    auto readFileBytes = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto amplitudeRatio = [](const std::vector<float> &x, const std::vector<float> &b) -> double {
        double dotXB = 0.0, dotBB = 0.0;
        const std::size_t n = std::min(x.size(), b.size());
        for (std::size_t i = 0; i < n; ++i) {
            dotXB += static_cast<double>(x[i]) * static_cast<double>(b[i]);
            dotBB += static_cast<double>(b[i]) * static_cast<double>(b[i]);
        }
        return (dotBB > 1e-12) ? (dotXB / dotBB) : 0.0;
    };

    // Exact PR #21 repro: 60-view CBCT cylinder-with-pin phantom, CpuOnly, 10 views/batch, >=2 slabs (36 slices).
    // Never edits checkpoint.json or any slab_*.bin — mutates/replaces ONLY the projection archive!
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 80;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 39.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-16.0, 16.0, -16.0, 16.0, -9.0, 9.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    ASSERT_EQ(nz, 36);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              g.voxelWidthMm, g.voxelHeightMm, 12.0, 5.0, -3.0);
    LeapReconBackend cpuLeap;
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    const QJsonObject cbctSessJson = buildCbctSessionJson(QStringLiteral("cbct_prefix_guard"), g, 60, 60, 360.0);
    auto makeCbctOpts = [&](const QString &outDir, const QString &tid) {
        IncrementalSessionOptions o;
        o.exportOpts.outputDir = outDir;
        o.exportOpts.bitDepth = OutputBitDepth::UInt16;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.taskId = tid;
        o.maxViewsPerIncrementalUnit = 10;
        return o;
    };
    auto writeCbctViews = [&](SessionWriterHelper &w, int lo0, int hi0Excl, int scaleIdx1Based, float scaleFactor) {
        for (int i = lo0; i < hi0Excl; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            if (scaleIdx1Based > 0 && (i + 1) == scaleIdx1Based) {
                for (float &v : f) v *= scaleFactor;
            }
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
    };
    auto resetDirClean = [](const QString &dirPath) {
        QDir(dirPath).removeRecursively();
        QDir().mkpath(dirPath);
    };

    // Build clean 60-view CBCT reference
    QTemporaryDir refSrcDir, refOutDir;
    ASSERT_TRUE(refSrcDir.isValid() && refOutDir.isValid());
    {
        SessionWriterHelper wRef{refSrcDir.path()};
        wRef.writeSessionJson(cbctSessJson);
        writeCbctViews(wRef, 0, 60, -1, 1.0f);
        wRef.writeFinalJson(QStringLiteral("Completed"), 60, true);
    }
    QString err;
    std::vector<float> baseMid;
    QByteArray baseMidTiff;
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(refSrcDir.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(refOutDir.path(), QStringLiteral("cbct_pfx_ref"));
        LeapIncrementalReconSession sRef;
        ASSERT_TRUE(sRef.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_TRUE(sRef.stepIncremental().ok);
        const auto fin = sRef.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_TRUE(sRef.copySliceFloat32(nz / 2, &baseMid));
        baseMidTiff = readFileBytes(sessionSliceTiffPath(refOutDir.path(), opts.exportOpts.filePrefix, nz / 2));
        ASSERT_FALSE(baseMidTiff.isEmpty());
    }

    // ------------------------------------------------------------------------
    // 1) Cross-process CBCT: same prefix + tail append, old view #21 x1.5 replaced by clean archive,
    //    and consumed prefix shortened (41 -> 25 -> 60)!
    // ------------------------------------------------------------------------
    enum class CbctCase { SamePrefixTailAppend, View21ChangedCleanRestored, PrefixShortened };
    auto runCbctCrossProcess = [&](CbctCase mode, const QString &tag) {
        QTemporaryDir runDir, outDir;
        ASSERT_TRUE(runDir.isValid() && outDir.isValid());
        const auto opts = makeCbctOpts(outDir.path(), tag);
        SessionWriterHelper w1{runDir.path()};
        w1.writeSessionJson(cbctSessJson);
        writeCbctViews(w1, 0, 41, (mode == CbctCase::View21ChangedCleanRestored) ? 21 : -1, 1.5f);

        {
            auto src1 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src1->open(runDir.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(src1, roi, opts, &err)) << err.toStdString();
            const auto st = s1.stepIncremental();
            ASSERT_TRUE(st.ok) << st.errorText.toStdString();
            ASSERT_EQ(st.progress.processedUpToIndex, 40);
            s1.requestPause(QStringLiteral("Pause at 40"));
            const auto stP = s1.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            ASSERT_TRUE(s1.pauseStatus().checkpointPersisted);
        }

        if (mode == CbctCase::SamePrefixTailAppend) {
            writeCbctViews(w1, 41, 60, -1, 1.0f);
            w1.writeFinalJson(QStringLiteral("Completed"), 60, true);
        } else if (mode == CbctCase::View21ChangedCleanRestored) {
            // Exact review repro: restore complete clean 60-view archive at the SAME path with identical scan_session.json!
            resetDirClean(runDir.path());
            SessionWriterHelper wClean{runDir.path()};
            wClean.writeSessionJson(cbctSessJson);
            writeCbctViews(wClean, 0, 60, -1, 1.0f);
            wClean.writeFinalJson(QStringLiteral("Completed"), 60, true);
        } else if (mode == CbctCase::PrefixShortened) {
            resetDirClean(runDir.path());
            SessionWriterHelper wShort{runDir.path()};
            wShort.writeSessionJson(cbctSessJson);
            writeCbctViews(wShort, 0, 25, -1, 1.0f);
            auto srcShort = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(srcShort->open(runDir.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession sShort;
            ASSERT_TRUE(sShort.open(srcShort, roi, opts, &err)) << err.toStdString();
            EXPECT_EQ(sShort.progress().processedUpToIndex, 0);
            EXPECT_EQ(sShort.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
            EXPECT_FALSE(sShort.pauseStatus().checkpointPersisted);
            EXPECT_FALSE(sShort.pauseStatus().checkpointError.isEmpty());
            const auto finShort = sShort.finalizeAndVerify();
            EXPECT_FALSE(finShort.publishable);

            // Now complete remaining views 26..60 cleanly -> fresh reopen recomputes cleanly to 1 +/- 1e-4!
            writeCbctViews(wShort, 25, 60, -1, 1.0f);
            wShort.writeFinalJson(QStringLiteral("Completed"), 60, true);
        }

        auto src2 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src2->open(runDir.path(), &err)) << err.toStdString();
        ASSERT_TRUE(src2->verifyFinalManifestIntegrity(true).publishable);
        LeapIncrementalReconSession s2;
        ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
        if (mode == CbctCase::SamePrefixTailAppend) {
            EXPECT_EQ(s2.progress().processedUpToIndex, 40) << tag.toStdString();
            EXPECT_TRUE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
        } else {
            EXPECT_EQ(s2.progress().processedUpToIndex, 0) << tag.toStdString();
            EXPECT_FALSE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            if (mode == CbctCase::View21ChangedCleanRestored) {
                EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart) << tag.toStdString();
                EXPECT_FALSE(s2.pauseStatus().checkpointError.isEmpty()) << tag.toStdString();
            }
        }
        ASSERT_TRUE(s2.stepIncremental().ok);
        const auto fin = s2.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << tag.toStdString() << ": " << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        std::vector<float> mid;
        ASSERT_TRUE(s2.copySliceFloat32(nz / 2, &mid));
        EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-4) << tag.toStdString();
        EXPECT_LT(compareVolumes(mid, baseMid).relL2, 1e-4) << tag.toStdString();
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff)
            << tag.toStdString();
    };
    runCbctCrossProcess(CbctCase::SamePrefixTailAppend, QStringLiteral("cbct_pfx_same_append"));
    runCbctCrossProcess(CbctCase::View21ChangedCleanRestored, QStringLiteral("cbct_pfx_view21_changed"));
    runCbctCrossProcess(CbctCase::PrefixShortened, QStringLiteral("cbct_pfx_shortened"));

    // ------------------------------------------------------------------------
    // 2) Same-process CBCT resumeFromPause: tail append succeeds; prefix rewrite or truncation -> Conflict!
    // ------------------------------------------------------------------------
    for (int mode = 0; mode < 3; ++mode) {
        QTemporaryDir runDir, outDir;
        ASSERT_TRUE(runDir.isValid() && outDir.isValid());
        const QString tag = QStringLiteral("cbct_inproc_%1").arg(mode);
        const auto opts = makeCbctOpts(outDir.path(), tag);
        SessionWriterHelper w{runDir.path()};
        w.writeSessionJson(cbctSessJson);
        writeCbctViews(w, 0, 41, (mode == 1) ? 21 : -1, 1.5f);

        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(runDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_EQ(s.stepIncremental().progress.processedUpToIndex, 40);
        s.requestPause(QStringLiteral("Same-process pause at 40"));
        ASSERT_EQ(s.stepIncremental().state, SessionRunState::Paused);

        if (mode == 0) {
            // Normal tail append while paused in-process -> resumes cleanly!
            writeCbctViews(w, 41, 60, -1, 1.0f);
            w.writeFinalJson(QStringLiteral("Completed"), 60, true);
            ASSERT_TRUE(s.resumeFromPause(&err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            std::vector<float> mid;
            ASSERT_TRUE(s.copySliceFloat32(nz / 2, &mid));
            EXPECT_NEAR(amplitudeRatio(mid, baseMid), 1.0, 1e-4);
            EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, nz / 2)), baseMidTiff);
        } else if (mode == 1) {
            // Replace archive with clean 60 views (larger JSONL, modified prefix line 21) -> Conflict!
            resetDirClean(runDir.path());
            SessionWriterHelper wClean{runDir.path()};
            wClean.writeSessionJson(cbctSessJson);
            writeCbctViews(wClean, 0, 60, -1, 1.0f);
            wClean.writeFinalJson(QStringLiteral("Completed"), 60, true);
            QString rErr;
            EXPECT_FALSE(s.resumeFromPause(&rErr));
            EXPECT_EQ(s.state(), SessionRunState::Conflict);
            const auto fin = s.finalizeAndVerify();
            EXPECT_FALSE(fin.publishable);
            EXPECT_EQ(fin.state, SessionRunState::Conflict);
        } else {
            // Shorten prefix on disk (41 -> 20 views) while paused in-process -> Conflict!
            resetDirClean(runDir.path());
            SessionWriterHelper wShort{runDir.path()};
            wShort.writeSessionJson(cbctSessJson);
            writeCbctViews(wShort, 0, 20, -1, 1.0f);
            QString rErr;
            EXPECT_FALSE(s.resumeFromPause(&rErr));
            EXPECT_EQ(s.state(), SessionRunState::Conflict);
            const auto fin = s.finalizeAndVerify();
            EXPECT_FALSE(fin.publishable);
            EXPECT_EQ(fin.state, SessionRunState::Conflict);
        }
    }

    // ------------------------------------------------------------------------
    // 3) Helical shared recovery layer: same-prefix tail append, old view changed, prefix shortened,
    //    AND same-process resumeFromPause conflict!
    // ------------------------------------------------------------------------
    {
        const int hViews = 54;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 3.0;
        hp.rebinRows = 32;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 6.0, 18.0};
        const double hVoxelMm = hp.pixelSizeMm / (hp.sddMm / hp.sodMm);
        const int hNx = hRoi.nx(hVoxelMm), hNy = hRoi.ny(hVoxelMm), hNz = hRoi.nz(hVoxelMm);
        const std::uint64_t hCap = static_cast<std::uint64_t>(hNx) * static_cast<std::uint64_t>(hNy) * sizeof(float) * 12ULL;

        QJsonObject hsj;
        hsj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        hsj.insert(QStringLiteral("schemaVersion"), 1);
        hsj.insert(QStringLiteral("runId"), QStringLiteral("helical_pfx_guard"));
        hsj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        hsj.insert(QStringLiteral("plannedTrajectory"),
                   QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                               {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                               {QStringLiteral("plannedStartAngleDeg"), 0.0},
                               {QStringLiteral("plannedAngularSpanDeg"), 1080.0},
                               {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                               {QStringLiteral("helical"),
                                QJsonObject{{QStringLiteral("enabled"), true},
                                            {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                            {QStringLiteral("plannedTurns"), hp.turns},
                                            {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                            {QStringLiteral("szOriginMm"), 100.0},
                                            {QStringLiteral("dzOriginMm"), 105.0},
                                            {QStringLiteral("szToObjectZSign"), 1}}}});
        hsj.insert(QStringLiteral("geometry"),
                   QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("h-pfx-v1")},
                               {QStringLiteral("sodMm"), hp.sodMm},
                               {QStringLiteral("sddMm"), hp.sddMm},
                               {QStringLiteral("detector"),
                                QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                            {QStringLiteral("modeId"), QStringLiteral("M0")},
                                            {QStringLiteral("binX"), 1},
                                            {QStringLiteral("binY"), 1},
                                            {QStringLiteral("rawWidth"), hp.detCols},
                                            {QStringLiteral("rawHeight"), hp.detRows},
                                            {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                            {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                            {QStringLiteral("clockwiseDegrees"), 0},
                                            {QStringLiteral("flipX"), false},
                                            {QStringLiteral("flipY"), false},
                                            {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                            {QStringLiteral("corResidualPx"), 0.0}}}});
        hsj.insert(QStringLiteral("intensity"),
                   QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                               {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                               {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                               {QStringLiteral("endianness"), QStringLiteral("Little")},
                               {QStringLiteral("headerBytes"), 0},
                               {QStringLiteral("validBits"), 32}});

        std::vector<float> hProj(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.05f);
        for (int r = 4; r < hp.detRows - 4; ++r) {
            for (int c = 18; c < 30; ++c) hProj[static_cast<std::size_t>(r) * hp.detCols + c] = 0.65f;
        }
        auto writeHelicalViews = [&](SessionWriterHelper &w, int lo0, int hi0Excl, int scaleIdx1Based, float scaleFactor) {
            for (int i = lo0; i < hi0Excl; ++i) {
                std::vector<float> f = hProj;
                if (scaleIdx1Based > 0 && (i + 1) == scaleIdx1Based) {
                    for (float &v : f) v *= scaleFactor;
                }
                const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
                const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
                w.appendProjectionFloat32Raw(i + 1, f, hp.detCols, hp.detRows, ang,
                                             100.0 + i * dzF, 105.0 + i * dzF, 120.0);
            }
        };
        auto makeHOpts = [&](const QString &oDir, const QString &tid) {
            IncrementalSessionOptions o;
            o.exportOpts.outputDir = oDir;
            o.exportOpts.bitDepth = OutputBitDepth::UInt16;
            o.taskId = tid;
            o.maxResidentVolumeBytesOverride = hCap;
            return o;
        };

        QTemporaryDir dirHRef, outHRef;
        ASSERT_TRUE(dirHRef.isValid() && outHRef.isValid());
        {
            SessionWriterHelper wh{dirHRef.path()};
            wh.writeSessionJson(hsj);
            writeHelicalViews(wh, 0, hViews, -1, 1.0f);
            wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);
        }
        std::vector<float> hBaseMid;
        QByteArray hBaseMidTiff;
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirHRef.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHRef.path(), QStringLiteral("h_pfx_ref"));
            HelicalIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, hRoi, opts, &err)) << err.toStdString();
            ASSERT_EQ(sB.progress().totalSlabs, 2);
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_TRUE(sB.copySliceFloat32(hNz / 2, &hBaseMid));
            hBaseMidTiff = readFileBytes(sessionSliceTiffPath(outHRef.path(), opts.exportOpts.filePrefix, hNz / 2));
            ASSERT_FALSE(hBaseMidTiff.isEmpty());
        }

        // Cross-process Helical: commit 42 views (completes slab 0 [reqAdj=40] while slab 1 [reqAdj=49] is pending):
        //  mode 0: append 43..54 (same prefix -> resumes slab 0 cleanly!)
        //  mode 1: replace with clean 54 views after view #10 was 1.5x -> discards slab 0, recomputes cleanly (~1.0!)
        //  mode 2: shorten prefix to 12 views -> discards slab 0, then completing 13..54 recomputes cleanly (~1.0!)
        for (int mode = 0; mode < 3; ++mode) {
            QTemporaryDir hDir, hOut;
            ASSERT_TRUE(hDir.isValid() && hOut.isValid());
            const QString tag = QStringLiteral("h_pfx_xproc_%1").arg(mode);
            const auto opts = makeHOpts(hOut.path(), tag);
            SessionWriterHelper w{hDir.path()};
            w.writeSessionJson(hsj);
            writeHelicalViews(w, 0, 42, (mode == 1) ? 10 : -1, 1.5f);

            int pausedCompleted = 0;
            {
                auto src = std::make_shared<CommittedStreamProjectionSource>();
                ASSERT_TRUE(src->open(hDir.path(), &err)) << err.toStdString();
                HelicalIncrementalReconSession s1;
                ASSERT_TRUE(s1.open(src, hRoi, opts, &err)) << err.toStdString();
                ASSERT_TRUE(s1.stepIncremental().ok);
                pausedCompleted = s1.progress().completedSlabs;
                ASSERT_EQ(pausedCompleted, 1);
                s1.requestPause(QStringLiteral("Helical partial pause"));
                ASSERT_EQ(s1.stepIncremental().state, SessionRunState::Paused);
            }

            if (mode == 0) {
                writeHelicalViews(w, 42, hViews, -1, 1.0f);
                w.writeFinalJson(QStringLiteral("Completed"), hViews, true);
            } else if (mode == 1) {
                resetDirClean(hDir.path());
                SessionWriterHelper wC{hDir.path()};
                wC.writeSessionJson(hsj);
                writeHelicalViews(wC, 0, hViews, -1, 1.0f);
                wC.writeFinalJson(QStringLiteral("Completed"), hViews, true);
            } else {
                resetDirClean(hDir.path());
                SessionWriterHelper wS{hDir.path()};
                wS.writeSessionJson(hsj);
                writeHelicalViews(wS, 0, 12, -1, 1.0f);
                auto srcS = std::make_shared<CommittedStreamProjectionSource>();
                ASSERT_TRUE(srcS->open(hDir.path(), &err)) << err.toStdString();
                HelicalIncrementalReconSession sS;
                ASSERT_TRUE(sS.open(srcS, hRoi, opts, &err)) << err.toStdString();
                EXPECT_EQ(sS.progress().completedSlabs, 0);
                EXPECT_EQ(sS.pauseStatus().resumeGranularity, ResumeGranularity::FromStart);
                EXPECT_FALSE(sS.finalizeAndVerify().publishable);
                writeHelicalViews(wS, 12, hViews, -1, 1.0f);
                wS.writeFinalJson(QStringLiteral("Completed"), hViews, true);
            }

            auto src2 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src2->open(hDir.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(src2, hRoi, opts, &err)) << err.toStdString();
            if (mode == 0) {
                EXPECT_EQ(s2.progress().completedSlabs, pausedCompleted) << tag.toStdString();
                EXPECT_TRUE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            } else {
                EXPECT_EQ(s2.progress().completedSlabs, 0) << tag.toStdString();
                EXPECT_FALSE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
                if (mode == 1) {
                    EXPECT_EQ(s2.pauseStatus().resumeGranularity, ResumeGranularity::FromStart) << tag.toStdString();
                }
            }
            ASSERT_TRUE(s2.stepIncremental().ok);
            const auto fin = s2.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << tag.toStdString() << ": " << fin.errorText.toStdString();
            std::vector<float> hMid;
            ASSERT_TRUE(s2.copySliceFloat32(hNz / 2, &hMid));
            EXPECT_NEAR(amplitudeRatio(hMid, hBaseMid), 1.0, 1e-4) << tag.toStdString();
            EXPECT_EQ(readFileBytes(sessionSliceTiffPath(hOut.path(), opts.exportOpts.filePrefix, hNz / 2)), hBaseMidTiff)
                << tag.toStdString();
        }

        // Same-process Helical resumeFromPause after replacing archive with modified prefix -> Conflict!
        {
            QTemporaryDir hDir, hOut;
            ASSERT_TRUE(hDir.isValid() && hOut.isValid());
            const auto opts = makeHOpts(hOut.path(), QStringLiteral("h_pfx_inproc_conflict"));
            SessionWriterHelper w{hDir.path()};
            w.writeSessionJson(hsj);
            writeHelicalViews(w, 0, 42, 10, 1.5f);
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(hDir.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);
            ASSERT_GE(s.progress().completedSlabs, 1);
            s.requestPause(QStringLiteral("Helical in-proc pause"));
            ASSERT_EQ(s.stepIncremental().state, SessionRunState::Paused);

            resetDirClean(hDir.path());
            SessionWriterHelper wClean{hDir.path()};
            wClean.writeSessionJson(hsj);
            writeHelicalViews(wClean, 0, hViews, -1, 1.0f);
            wClean.writeFinalJson(QStringLiteral("Completed"), hViews, true);

            QString rErr;
            EXPECT_FALSE(s.resumeFromPause(&rErr));
            EXPECT_EQ(s.state(), SessionRunState::Conflict);
            const auto fin = s.finalizeAndVerify();
            EXPECT_FALSE(fin.publishable);
            EXPECT_EQ(fin.state, SessionRunState::Conflict);
        }
    }
}

TEST(CtReconStreaming, FinalExportSliceContentTamperAndCompleteParamDigestRejection) {
    auto readFileBytes = [](const QString &p) -> QByteArray {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    };
    auto writeBytesChecked = [](const QString &p, const QByteArray &data) {
        QFile f(p);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate)) << p.toStdString();
        ASSERT_EQ(f.write(data), data.size());
        ASSERT_TRUE(f.flush());
    };
    auto mutateOneUInt16Pixel = [](const QString &tiffPath, int w, int h, double voxelMm) {
        helical::DatasetScanInfo info;
        info.valid = true;
        info.framePaths = {tiffPath};
        info.format = helical::ProjectionFormat::TiffUInt16;
        helical::HelicalGeometryParams hp;
        hp.detCols = w;
        hp.detRows = h;
        hp.verticalFlip = false;
        std::vector<float> px;
        QString lErr;
        ASSERT_TRUE(helical::loadProjectionFloat32(info, hp, 0, &px, &lErr)) << lErr.toStdString();
        ASSERT_EQ(px.size(), static_cast<std::size_t>(w) * static_cast<std::size_t>(h));
        std::vector<std::uint16_t> u16(px.size());
        for (std::size_t i = 0; i < px.size(); ++i) {
            u16[i] = static_cast<std::uint16_t>(std::lround(px[i]));
        }
        const std::size_t centerIdx = static_cast<std::size_t>(h / 2) * static_cast<std::size_t>(w) + static_cast<std::size_t>(w / 2);
        u16[centerIdx] = static_cast<std::uint16_t>(u16[centerIdx] ^ 1u);
        QString sErr;
        ASSERT_TRUE(helical::saveSliceTiffUInt16Raw(tiffPath, u16.data(), w, h, voxelMm, &sErr)) << sErr.toStdString();
    };

    // ------------------------------------------------------------------------
    // Part 1: CBCT real FinalExport pause + same-size slice swap + 1-pixel tamper + normal resume
    //         (cross-process reopen AND same-process resumeFromPause)
    // ------------------------------------------------------------------------
    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 64;
    g.detRows = 80;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = 0.5;
    g.voxelHeightMm = 0.5;
    g.uCorPx = 31.5;
    g.vCenterPx = 39.5;
    g.totalFrames = 60;
    g.projsPerTurn = 60;
    g.angularSpanDeg = 360.0;

    const ReconRoiBox roi{-16.0, 16.0, -16.0, 16.0, -9.0, 9.0};
    const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
    ASSERT_EQ(nx, 64);
    ASSERT_EQ(ny, 64);
    ASSERT_EQ(nz, 36);

    // Build phantom with Z-localized asymmetric feature so slice 0 and slice nz/2 differ clearly
    std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                        g.voxelWidthMm, g.voxelHeightMm, 12.0, 5.0, -3.0);
    for (int iz = 0; iz < nz; ++iz) {
        const double zMm = roi.zMinMm + (static_cast<double>(iz) + 0.5) * g.voxelHeightMm;
        if (zMm < -4.0) {
            for (int iy = 0; iy < ny; ++iy) {
                const double yMm = roi.yMinMm + (static_cast<double>(iy) + 0.5) * g.voxelWidthMm;
                for (int ix = 0; ix < nx; ++ix) {
                    const double xMm = roi.xMinMm + (static_cast<double>(ix) + 0.5) * g.voxelWidthMm;
                    if (std::hypot(xMm + 5.5, yMm - 4.5) <= 3.0) {
                        phantom[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] += 0.25f;
                    }
                }
            }
        }
    }

    LeapReconBackend cpuLeap;
    const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    // Inject mild deterministic detector-column ring bias so LeapFastRing iterations=5 vs 60 diverge reliably
    std::vector<float> ringProjs = fp.projections;
    for (int v = 0; v < 60; ++v) {
        for (int r = 0; r < g.detRows; ++r) {
            ringProjs[static_cast<std::size_t>(v) * frameN + static_cast<std::size_t>(r) * g.detCols + 26] += 0.14f;
            ringProjs[static_cast<std::size_t>(v) * frameN + static_cast<std::size_t>(r) * g.detCols + 38] -= 0.12f;
        }
    }

    const QJsonObject cbctSessJson = buildCbctSessionJson(QStringLiteral("cbct_fin_tamper"), g, 60, 60, 360.0);
    QTemporaryDir cbctRunDir, cbctBaseOut;
    ASSERT_TRUE(cbctRunDir.isValid() && cbctBaseOut.isValid());
    {
        SessionWriterHelper w{cbctRunDir.path()};
        w.writeSessionJson(cbctSessJson);
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(ringProjs.begin() + static_cast<std::size_t>(i) * frameN,
                                 ringProjs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)], 0.0, 0.0, 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);
    }

    auto makeCbctOpts = [&](const QString &outDir, const QString &tid) {
        IncrementalSessionOptions o;
        o.exportOpts.outputDir = outDir;
        o.exportOpts.bitDepth = OutputBitDepth::UInt16;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.taskId = tid;
        o.maxViewsPerIncrementalUnit = 20;
        return o;
    };

    QString err;
    std::vector<QByteArray> baseTiffs(static_cast<std::size_t>(nz));
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(cbctRunDir.path(), &err)) << err.toStdString();
        const auto opts = makeCbctOpts(cbctBaseOut.path(), QStringLiteral("cbct_fin_ref"));
        LeapIncrementalReconSession sRef;
        ASSERT_TRUE(sRef.open(src, roi, opts, &err)) << err.toStdString();
        ASSERT_TRUE(sRef.stepIncremental().ok);
        const auto fin = sRef.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_EQ(fin.exportedSlices, nz);
        for (int z = 0; z < nz; ++z) {
            baseTiffs[static_cast<std::size_t>(z)] =
                readFileBytes(sessionSliceTiffPath(cbctBaseOut.path(), opts.exportOpts.filePrefix, z));
            ASSERT_FALSE(baseTiffs[static_cast<std::size_t>(z)].isEmpty());
        }
    }
    ASSERT_EQ(baseTiffs[0].size(), baseTiffs[static_cast<std::size_t>(nz / 2)].size());
    ASSERT_NE(baseTiffs[0], baseTiffs[static_cast<std::size_t>(nz / 2)]);

    enum class TamperKind { NormalUntouched, SameSizeSliceSwap, SinglePixelFlip, InProcessSameSizeSwap };
    auto runCbctFinalExportCase = [&](TamperKind kind, const QString &tag) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        const auto opts = makeCbctOpts(outDir.path(), tag);
        const QString slice0Path = sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, 0);

        bool captured = false;
        std::unique_ptr<LeapIncrementalReconSession> keptSession;
        for (int attempt = 0; attempt < 25 && !captured; ++attempt) {
            QDir(outDir.path()).removeRecursively();
            QDir().mkpath(outDir.path());
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(cbctRunDir.path(), &err)) << err.toStdString();
            auto s = std::make_unique<LeapIncrementalReconSession>();
            ASSERT_TRUE(s->open(src, roi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(s->stepIncremental().ok);

            std::atomic<bool> finDone{false};
            std::thread watcher([&]() {
                while (!finDone.load(std::memory_order_acquire)) {
                    if (QFileInfo::exists(slice0Path)) {
                        s->requestPause(QStringLiteral("Pause mid-FinalExport"));
                        return;
                    }
                    std::this_thread::yield();
                }
            });
            const auto finP = s->finalizeAndVerify();
            finDone.store(true, std::memory_order_release);
            watcher.join();

            if (finP.state == SessionRunState::Paused &&
                s->pauseStatus().parkedPhase == SessionExecutionPhase::FinalExport &&
                finP.exportedSlices > 0 && finP.exportedSlices < nz &&
                QFileInfo::exists(slice0Path)) {
                captured = true;
                if (kind == TamperKind::InProcessSameSizeSwap) {
                    keptSession = std::move(s);
                }
            }
        }
        ASSERT_TRUE(captured) << "Failed to capture real CBCT FinalExport pause for " << tag.toStdString();

        if (kind == TamperKind::SameSizeSliceSwap || kind == TamperKind::InProcessSameSizeSwap) {
            writeBytesChecked(slice0Path, baseTiffs[static_cast<std::size_t>(nz / 2)]);
            // Structure-only check is fooled by same-size middle slice!
            ASSERT_TRUE(helical::validateExistingSliceTiff(slice0Path, nx, ny, helical::OutputBitDepth::UInt16));
            ASSERT_EQ(readFileBytes(slice0Path), baseTiffs[static_cast<std::size_t>(nz / 2)]);
        } else if (kind == TamperKind::SinglePixelFlip) {
            const qint64 origSize = QFileInfo(slice0Path).size();
            mutateOneUInt16Pixel(slice0Path, nx, ny, g.voxelWidthMm);
            ASSERT_EQ(QFileInfo(slice0Path).size(), origSize);
            ASSERT_TRUE(helical::validateExistingSliceTiff(slice0Path, nx, ny, helical::OutputBitDepth::UInt16));
            ASSERT_NE(readFileBytes(slice0Path), baseTiffs[0]);
        }

        if (kind == TamperKind::InProcessSameSizeSwap) {
            ASSERT_TRUE(keptSession != nullptr);
            ASSERT_TRUE(keptSession->resumeFromPause(&err)) << err.toStdString();
            const auto fin2 = keptSession->finalizeAndVerify();
            ASSERT_TRUE(fin2.ok && fin2.publishable) << tag.toStdString() << ": " << fin2.errorText.toStdString();
            ASSERT_EQ(fin2.exportedSlices, nz);
        } else {
            auto src2 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src2->open(cbctRunDir.path(), &err)) << err.toStdString();
            LeapIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(src2, roi, opts, &err)) << err.toStdString();
            EXPECT_TRUE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            const auto fin2 = s2.finalizeAndVerify();
            ASSERT_TRUE(fin2.ok && fin2.publishable) << tag.toStdString() << ": " << fin2.errorText.toStdString();
            ASSERT_EQ(fin2.exportedSlices, nz);
        }
        for (int z = 0; z < nz; ++z) {
            EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, z)),
                      baseTiffs[static_cast<std::size_t>(z)])
                << tag.toStdString() << " slice=" << z;
        }
    };
    runCbctFinalExportCase(TamperKind::NormalUntouched, QStringLiteral("cbct_fin_normal"));
    runCbctFinalExportCase(TamperKind::SameSizeSliceSwap, QStringLiteral("cbct_fin_swap_mid"));
    runCbctFinalExportCase(TamperKind::SinglePixelFlip, QStringLiteral("cbct_fin_1px_flip"));
    runCbctFinalExportCase(TamperKind::InProcessSameSizeSwap, QStringLiteral("cbct_fin_inproc_swap"));

    // ------------------------------------------------------------------------
    // Part 2: Helical shared layer FinalExport pause + same-size slice swap + 1-pixel tamper + normal resume
    // ------------------------------------------------------------------------
    {
        const int hViews = 54;
        helical::HelicalGeometryParams hp;
        hp.sodMm = 200.0;
        hp.sddMm = 400.0;
        hp.detCols = 48;
        hp.detRows = 32;
        hp.pixelSizeMm = 1.0;
        hp.voxelSizeMm = 1.0;
        hp.uCorPx = 23.5;
        hp.totalFrames = hViews;
        hp.projsPerTurn = 18;
        hp.pitchMmPerTurn = 12.0;
        hp.turns = 3.0;
        hp.rebinRows = 32;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 6.0, 18.0};
        const double hVoxelMm = hp.pixelSizeMm / (hp.sddMm / hp.sodMm);
        const int hNx = hRoi.nx(hVoxelMm), hNy = hRoi.ny(hVoxelMm), hNz = hRoi.nz(hVoxelMm);
        const std::uint64_t hCap = static_cast<std::uint64_t>(hNx) * static_cast<std::uint64_t>(hNy) * sizeof(float) * 12ULL;

        QJsonObject hsj;
        hsj.insert(QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1"));
        hsj.insert(QStringLiteral("schemaVersion"), 1);
        hsj.insert(QStringLiteral("runId"), QStringLiteral("helical_fin_tamper"));
        hsj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        hsj.insert(QStringLiteral("plannedTrajectory"),
                   QJsonObject{{QStringLiteral("plannedProjectionCount"), hViews},
                               {QStringLiteral("projsPerTurn"), hp.projsPerTurn},
                               {QStringLiteral("plannedStartAngleDeg"), 0.0},
                               {QStringLiteral("plannedAngularSpanDeg"), 1080.0},
                               {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                               {QStringLiteral("helical"),
                                QJsonObject{{QStringLiteral("enabled"), true},
                                            {QStringLiteral("plannedPitchMmPerTurn"), hp.pitchMmPerTurn},
                                            {QStringLiteral("plannedTurns"), hp.turns},
                                            {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                            {QStringLiteral("szOriginMm"), 100.0},
                                            {QStringLiteral("dzOriginMm"), 105.0},
                                            {QStringLiteral("szToObjectZSign"), 1}}}});
        hsj.insert(QStringLiteral("geometry"),
                   QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("h-fin-v1")},
                               {QStringLiteral("sodMm"), hp.sodMm},
                               {QStringLiteral("sddMm"), hp.sddMm},
                               {QStringLiteral("detector"),
                                QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                            {QStringLiteral("modeId"), QStringLiteral("M0")},
                                            {QStringLiteral("binX"), 1},
                                            {QStringLiteral("binY"), 1},
                                            {QStringLiteral("rawWidth"), hp.detCols},
                                            {QStringLiteral("rawHeight"), hp.detRows},
                                            {QStringLiteral("pixelWidthMm"), hp.pixelSizeMm},
                                            {QStringLiteral("pixelHeightMm"), hp.pixelSizeMm},
                                            {QStringLiteral("clockwiseDegrees"), 0},
                                            {QStringLiteral("flipX"), false},
                                            {QStringLiteral("flipY"), false},
                                            {QStringLiteral("roi"), QJsonArray{0, 0, hp.detCols, hp.detRows}},
                                            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("principalPointOutputPx"), QJsonArray{23.5, 15.5}},
                                            {QStringLiteral("corInitMode"), QStringLiteral("LockedManual")},
                                            {QStringLiteral("corResidualPx"), 0.0}}}});
        hsj.insert(QStringLiteral("intensity"),
                   QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                               {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                               {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                               {QStringLiteral("endianness"), QStringLiteral("Little")},
                               {QStringLiteral("headerBytes"), 0},
                               {QStringLiteral("validBits"), 32}});

        QTemporaryDir dirH, outHRef;
        ASSERT_TRUE(dirH.isValid() && outHRef.isValid());
        {
            SessionWriterHelper wh{dirH.path()};
            wh.writeSessionJson(hsj);
            for (int i = 0; i < hViews; ++i) {
                std::vector<float> f(static_cast<std::size_t>(hp.detRows) * hp.detCols, 0.05f);
                const float zMod = 0.35f + 0.45f * static_cast<float>(i) / static_cast<float>(hViews - 1);
                for (int r = 4; r < hp.detRows - 4; ++r) {
                    const float rGrad = 0.2f * static_cast<float>(r) / static_cast<float>(hp.detRows);
                    for (int c = 18; c < 30; ++c) {
                        f[static_cast<std::size_t>(r) * hp.detCols + c] = zMod + rGrad;
                    }
                }
                const double ang = static_cast<double>(i) * (360.0 / hp.projsPerTurn);
                const double dzF = hp.pitchMmPerTurn / static_cast<double>(hp.projsPerTurn);
                wh.appendProjectionFloat32Raw(i + 1, f, hp.detCols, hp.detRows, ang,
                                              100.0 + i * dzF, 105.0 + i * dzF, 120.0);
            }
            wh.writeFinalJson(QStringLiteral("Completed"), hViews, true);
        }

        auto makeHOpts = [&](const QString &oDir, const QString &tid) {
            IncrementalSessionOptions o;
            o.exportOpts.outputDir = oDir;
            o.exportOpts.bitDepth = OutputBitDepth::UInt16;
            o.taskId = tid;
            o.maxResidentVolumeBytesOverride = hCap;
            return o;
        };

        std::vector<QByteArray> hBaseTiffs(static_cast<std::size_t>(hNz));
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
            const auto opts = makeHOpts(outHRef.path(), QStringLiteral("h_fin_ref"));
            HelicalIncrementalReconSession sB;
            ASSERT_TRUE(sB.open(src, hRoi, opts, &err)) << err.toStdString();
            ASSERT_TRUE(sB.stepIncremental().ok);
            const auto fin = sB.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            ASSERT_EQ(fin.exportedSlices, hNz);
            for (int z = 0; z < hNz; ++z) {
                hBaseTiffs[static_cast<std::size_t>(z)] =
                    readFileBytes(sessionSliceTiffPath(outHRef.path(), opts.exportOpts.filePrefix, z));
            }
        }
        ASSERT_EQ(hBaseTiffs[0].size(), hBaseTiffs[static_cast<std::size_t>(hNz / 2)].size());
        ASSERT_NE(hBaseTiffs[0], hBaseTiffs[static_cast<std::size_t>(hNz / 2)]);

        for (int mode = 0; mode < 3; ++mode) {
            QTemporaryDir outDir;
            ASSERT_TRUE(outDir.isValid());
            const QString tag = QStringLiteral("h_fin_case_%1").arg(mode);
            const auto opts = makeHOpts(outDir.path(), tag);
            const QString slice0Path = sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, 0);

            bool captured = false;
            for (int attempt = 0; attempt < 25 && !captured; ++attempt) {
                QDir(outDir.path()).removeRecursively();
                QDir().mkpath(outDir.path());
                auto src = std::make_shared<CommittedStreamProjectionSource>();
                ASSERT_TRUE(src->open(dirH.path(), &err)) << err.toStdString();
                HelicalIncrementalReconSession s;
                ASSERT_TRUE(s.open(src, hRoi, opts, &err)) << err.toStdString();
                ASSERT_TRUE(s.stepIncremental().ok);
                std::atomic<bool> finDone{false};
                std::thread watcher([&]() {
                    while (!finDone.load(std::memory_order_acquire)) {
                        if (QFileInfo::exists(slice0Path)) {
                            s.requestPause(QStringLiteral("Helical pause mid-FinalExport"));
                            return;
                        }
                        std::this_thread::yield();
                    }
                });
                const auto finP = s.finalizeAndVerify();
                finDone.store(true, std::memory_order_release);
                watcher.join();
                if (finP.state == SessionRunState::Paused &&
                    s.pauseStatus().parkedPhase == SessionExecutionPhase::FinalExport &&
                    finP.exportedSlices > 0 && finP.exportedSlices < hNz &&
                    QFileInfo::exists(slice0Path)) {
                    captured = true;
                }
            }
            ASSERT_TRUE(captured) << "Failed to capture Helical FinalExport pause for " << tag.toStdString();

            if (mode == 1) {
                writeBytesChecked(slice0Path, hBaseTiffs[static_cast<std::size_t>(hNz / 2)]);
                ASSERT_TRUE(helical::validateExistingSliceTiff(slice0Path, hNx, hNy, helical::OutputBitDepth::UInt16));
            } else if (mode == 2) {
                mutateOneUInt16Pixel(slice0Path, hNx, hNy, hVoxelMm);
                ASSERT_TRUE(helical::validateExistingSliceTiff(slice0Path, hNx, hNy, helical::OutputBitDepth::UInt16));
            }

            auto src2 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src2->open(dirH.path(), &err)) << err.toStdString();
            HelicalIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(src2, hRoi, opts, &err)) << err.toStdString();
            EXPECT_TRUE(s2.pauseStatus().checkpointPersisted) << tag.toStdString();
            const auto fin2 = s2.finalizeAndVerify();
            ASSERT_TRUE(fin2.ok && fin2.publishable) << tag.toStdString() << ": " << fin2.errorText.toStdString();
            ASSERT_EQ(fin2.exportedSlices, hNz);
            for (int z = 0; z < hNz; ++z) {
                EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outDir.path(), opts.exportOpts.filePrefix, z)),
                          hBaseTiffs[static_cast<std::size_t>(z)])
                    << tag.toStdString() << " slice=" << z;
            }
        }
    }

    // ------------------------------------------------------------------------
    // Part 3: Complete parameter digest & LeapFastRing iterations 5 -> 60 rejection
    // ------------------------------------------------------------------------
    auto makeRingOpts = [&](const QString &outDir, const QString &tid, int iterations) {
        IncrementalSessionOptions o = makeCbctOpts(outDir, tid);
        o.artifacts.ring.enabled = true;
        o.artifacts.ring.method = RingRemovalMethod::LeapFastRing;
        o.artifacts.ring.strength = 0.08;
        o.artifacts.ring.radiusPx = 4;
        o.artifacts.ring.iterations = iterations;
        return o;
    };

    QTemporaryDir outR5Ref, outR60Ref;
    ASSERT_TRUE(outR5Ref.isValid() && outR60Ref.isValid());
    QByteArray r5MidTiff, r60MidTiff;
    std::vector<QByteArray> r60AllTiffs(static_cast<std::size_t>(nz));
    {
        auto src5 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src5->open(cbctRunDir.path(), &err)) << err.toStdString();
        const auto opts5 = makeRingOpts(outR5Ref.path(), QStringLiteral("ring5_ref"), 5);
        LeapIncrementalReconSession s5;
        ASSERT_TRUE(s5.open(src5, roi, opts5, &err)) << err.toStdString();
        ASSERT_TRUE(s5.stepIncremental().ok);
        const auto fin5 = s5.finalizeAndVerify();
        ASSERT_TRUE(fin5.ok && fin5.publishable) << fin5.errorText.toStdString();
        r5MidTiff = readFileBytes(sessionSliceTiffPath(outR5Ref.path(), opts5.exportOpts.filePrefix, nz / 2));

        auto src60 = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src60->open(cbctRunDir.path(), &err)) << err.toStdString();
        const auto opts60 = makeRingOpts(outR60Ref.path(), QStringLiteral("ring60_ref"), 60);
        LeapIncrementalReconSession s60;
        ASSERT_TRUE(s60.open(src60, roi, opts60, &err)) << err.toStdString();
        ASSERT_TRUE(s60.stepIncremental().ok);
        const auto fin60 = s60.finalizeAndVerify();
        ASSERT_TRUE(fin60.ok && fin60.publishable) << fin60.errorText.toStdString();
        r60MidTiff = readFileBytes(sessionSliceTiffPath(outR60Ref.path(), opts60.exportOpts.filePrefix, nz / 2));
        for (int z = 0; z < nz; ++z) {
            r60AllTiffs[static_cast<std::size_t>(z)] =
                readFileBytes(sessionSliceTiffPath(outR60Ref.path(), opts60.exportOpts.filePrefix, z));
        }
    }
    ASSERT_FALSE(r5MidTiff.isEmpty());
    ASSERT_FALSE(r60MidTiff.isEmpty());
    ASSERT_NE(r5MidTiff, r60MidTiff) << "Independent LeapFastRing 5-iter vs 60-iter baselines must differ";

    // Pause a 5-iter LeapFastRing session in FinalExport -> changing iterations to 60 MUST Conflict & block publish!
    QTemporaryDir outR5Pause, outR60Fresh;
    ASSERT_TRUE(outR5Pause.isValid() && outR60Fresh.isValid());
    const QString ringTid = QStringLiteral("ring_iter_conflict_task");
    const auto optsR5Pause = makeRingOpts(outR5Pause.path(), ringTid, 5);
    const QString r5Slice0 = sessionSliceTiffPath(outR5Pause.path(), optsR5Pause.exportOpts.filePrefix, 0);
    bool capturedR5 = false;
    for (int attempt = 0; attempt < 25 && !capturedR5; ++attempt) {
        QDir(outR5Pause.path()).removeRecursively();
        QDir().mkpath(outR5Pause.path());
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src->open(cbctRunDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, optsR5Pause, &err)) << err.toStdString();
        ASSERT_TRUE(s.stepIncremental().ok);
        std::atomic<bool> finDone{false};
        std::thread watcher([&]() {
            while (!finDone.load(std::memory_order_acquire)) {
                if (QFileInfo::exists(r5Slice0)) {
                    s.requestPause(QStringLiteral("Pause 5-iter LeapFastRing mid-FinalExport"));
                    return;
                }
                std::this_thread::yield();
            }
        });
        const auto finP = s.finalizeAndVerify();
        finDone.store(true, std::memory_order_release);
        watcher.join();
        if (finP.state == SessionRunState::Paused &&
            s.pauseStatus().parkedPhase == SessionExecutionPhase::FinalExport &&
            finP.exportedSlices > 0 && finP.exportedSlices < nz) {
            capturedR5 = true;
        }
    }
    ASSERT_TRUE(capturedR5) << "Failed to capture 5-iter LeapFastRing FinalExport pause";

    // Reopen SAME task/dir with iterations=60 -> MUST reject as VersionConflict/Conflict and NEVER publish stale 5-iter!
    {
        auto src60Bad = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src60Bad->open(cbctRunDir.path(), &err)) << err.toStdString();
        const auto optsR60Same = makeRingOpts(outR5Pause.path(), ringTid, 60);
        LeapIncrementalReconSession sBad;
        QString badErr;
        EXPECT_FALSE(sBad.open(src60Bad, roi, optsR60Same, &badErr));
        EXPECT_EQ(sBad.state(), SessionRunState::Conflict);
        const auto finBad = sBad.finalizeAndVerify();
        EXPECT_FALSE(finBad.publishable);
        EXPECT_EQ(finBad.state, SessionRunState::Conflict);
    }

    // Reopen SAME task/dir with unchanged iterations=5 -> MUST still resume cleanly and match 5-iter baseline!
    {
        auto src5Same = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src5Same->open(cbctRunDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession s5Resume;
        ASSERT_TRUE(s5Resume.open(src5Same, roi, optsR5Pause, &err)) << err.toStdString();
        EXPECT_TRUE(s5Resume.pauseStatus().checkpointPersisted);
        const auto fin5Res = s5Resume.finalizeAndVerify();
        ASSERT_TRUE(fin5Res.ok && fin5Res.publishable) << fin5Res.errorText.toStdString();
        EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outR5Pause.path(), optsR5Pause.exportOpts.filePrefix, nz / 2)), r5MidTiff);
    }

    // Fresh run with iterations=60 -> matches independent 60-iter baseline slice-by-slice!
    {
        auto src60Clean = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(src60Clean->open(cbctRunDir.path(), &err)) << err.toStdString();
        const auto optsR60Clean = makeRingOpts(outR60Fresh.path(), QStringLiteral("ring60_clean"), 60);
        LeapIncrementalReconSession s60Clean;
        ASSERT_TRUE(s60Clean.open(src60Clean, roi, optsR60Clean, &err)) << err.toStdString();
        ASSERT_TRUE(s60Clean.stepIncremental().ok);
        const auto fin60Clean = s60Clean.finalizeAndVerify();
        ASSERT_TRUE(fin60Clean.ok && fin60Clean.publishable) << fin60Clean.errorText.toStdString();
        for (int z = 0; z < nz; ++z) {
            EXPECT_EQ(readFileBytes(sessionSliceTiffPath(outR60Fresh.path(), optsR60Clean.exportOpts.filePrefix, z)),
                      r60AllTiffs[static_cast<std::size_t>(z)])
                << "slice=" << z;
        }
    }

    // Complete parameter digest sensitivity matrix for every newly bound option field
    {
        auto srcH = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcH->open(cbctRunDir.path(), &err)) << err.toStdString();
        const ReconSessionHeader hdr = srcH->header();
        const IncrementalSessionOptions baseOpts = makeRingOpts(outR60Fresh.path(), QStringLiteral("digest_mat"), 5);
        const QString baseDigest = computeReconOptionsDigestSha256(hdr, roi, baseOpts);

        auto expectMutatedDiffers = [&](const char *label, const std::function<void(IncrementalSessionOptions &)> &mut) {
            IncrementalSessionOptions m = baseOpts;
            mut(m);
            EXPECT_NE(computeReconOptionsDigestSha256(hdr, roi, m), baseDigest) << "Digest ignored field: " << label;
        };
        expectMutatedDiffers("ring.iterations", [](auto &o) { o.artifacts.ring.iterations = 60; });
        expectMutatedDiffers("bhc.preset", [](auto &o) { o.artifacts.bhc.preset = BhcMaterialPreset::SteelCopper; });
        expectMutatedDiffers("bhc.dualAutoThreshold", [](auto &o) { o.artifacts.bhc.dualAutoThreshold = !o.artifacts.bhc.dualAutoThreshold; });
        expectMutatedDiffers("bhc.dualHighDensityThreshold", [](auto &o) { o.artifacts.bhc.dualHighDensityThreshold += 0.05; });
        expectMutatedDiffers("bhc.dualIterations", [](auto &o) { o.artifacts.bhc.dualIterations += 1; });
        expectMutatedDiffers("mar.autoThreshold", [](auto &o) { o.artifacts.mar.autoThreshold = !o.artifacts.mar.autoThreshold; });
        expectMutatedDiffers("mar.dilationPx", [](auto &o) { o.artifacts.mar.dilationPx += 2; });
        expectMutatedDiffers("autoCorSearchRangePx", [](auto &o) { o.autoCorSearchRangePx += 4.0; });
        expectMutatedDiffers("autoCorFineStepPx", [](auto &o) { o.autoCorFineStepPx *= 0.5; });
        expectMutatedDiffers("corReuseTolerancePx", [](auto &o) { o.corReuseTolerancePx += 0.25; });
        expectMutatedDiffers("enableProvisionalPreviewBeforeCor",
                             [](auto &o) { o.enableProvisionalPreviewBeforeCor = !o.enableProvisionalPreviewBeforeCor; });
        expectMutatedDiffers("executeDeferredStage2InFinalize",
                             [](auto &o) { o.executeDeferredStage2InFinalize = !o.executeDeferredStage2InFinalize; });
        expectMutatedDiffers("exportOpts.autoEstimateWindow", [](auto &o) { o.exportOpts.autoEstimateWindow = false; });
        expectMutatedDiffers("exportOpts.floatMin/Max", [](auto &o) {
            o.exportOpts.autoEstimateWindow = false;
            o.exportOpts.floatMin = -0.1f;
            o.exportOpts.floatMax = 0.9f;
        });
        expectMutatedDiffers("historicalCorRecords", [](auto &o) {
            VerifiedHistoricalCorRecord r;
            r.valid = true;
            r.sourceRunId = QStringLiteral("hist_01");
            r.verifiedCorResidualMm = 0.15;
            o.historicalCorRecords.push_back(r);
        });
    }
}

TEST(CtReconStreaming, TxAxisOutsideRoiAndMinOverlapGateOnlineOfflineResume) {
    const int nViews = 60;
    const ReconRoiBox roi{-22.0, 22.0, -22.0, 22.0, -4.0, 4.0};
    const double voxW = 0.5, voxH = 0.5;
    const int nx = roi.nx(voxW), ny = roi.ny(voxW), nz = roi.nz(voxH);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              voxW, voxH, 19.0, 8.0, -4.0);
    LeapReconBackend leap(/*forceCpu=*/true);

    auto runTxCoverageCase = [&](const QString &name, double txActualMm, double corResPx,
                                 double minTxOverlapPx, bool expectPublishable) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0;
        g.sddMm = 400.0;
        g.detCols = 80;
        g.detRows = 48;
        g.pixelWidthMm = 1.0;
        g.pixelHeightMm = 1.0;
        g.voxelWidthMm = voxW;
        g.voxelHeightMm = voxH;
        g.uCorPx = 39.5 + corResPx;
        g.vCenterPx = 23.5;
        g.totalFrames = nViews;
        g.projsPerTurn = nViews;
        g.angularSpanDeg = 360.0;
        g.txOffset.enabled = true;
        g.txOffset.txCenterMm = 120.0;
        g.txOffset.txActualMm = txActualMm;
        g.txOffset.txSignToDetectorU = +1;
        g.txOffset.detectorFlipX = false;
        g.offsetScan = true;

        const ForwardProjectResult fp = leap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok) << name.toStdString() << ": " << fp.errorText.toStdString();

        QTemporaryDir runDir;
        ASSERT_TRUE(runDir.isValid());
        SessionWriterHelper w;
        w.runDir = runDir.path();
        QJsonObject sessObj = buildCbctSessionJson(name, g, nViews, nViews, 360.0, false, 0, 0, corResPx);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("minTxOverlapPx"), minTxOverlapPx);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);
        w.writeSessionJson(sessObj);

        const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
        const std::vector<double> angles = g.effectiveAnglesDeg();

        // 1) Online session with pause/resume mid-way to verify online AND resumed publish gating
        QTemporaryDir outOn;
        ASSERT_TRUE(outOn.isValid());
        IncrementalSessionOptions optsOn;
        optsOn.hardwareProfile = HardwareProfile::CpuOnly;
        optsOn.exportOpts.outputDir = outOn.path();
        optsOn.exportOpts.filePrefix = name;
        optsOn.exportOpts.bitDepth = OutputBitDepth::UInt16;

        QString err;
        auto onlineSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(onlineSrc->open(runDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession onlineSess;
        ASSERT_TRUE(onlineSess.open(onlineSrc, roi, optsOn, &err)) << err.toStdString();

        for (int i = 0; i < 30; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txActualMm);
        }
        ASSERT_TRUE(onlineSess.stepIncremental().ok);
        onlineSess.requestPause(QStringLiteral("mid-scan"));
        ASSERT_TRUE(onlineSess.stepIncremental().ok);
        ASSERT_EQ(onlineSess.state(), SessionRunState::Paused);

        // Append remaining 30 views and resume into a brand-new session instance (resumed path)
        for (int i = 30; i < nViews; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txActualMm);
        }
        w.writeFinalJson(QStringLiteral("Completed"), nViews, true);

        auto resumeSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(resumeSrc->open(runDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession resumeSess;
        ASSERT_TRUE(resumeSess.open(resumeSrc, roi, optsOn, &err)) << err.toStdString();
        const auto finResumed = resumeSess.finalizeAndVerify();
        EXPECT_EQ(finResumed.publishable, expectPublishable) << name.toStdString() << " err=" << finResumed.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_FALSE(finResumed.ok);
            EXPECT_FALSE(finResumed.errorText.isEmpty());
            EXPECT_FALSE(QFileInfo::exists(QDir(outOn.path()).filePath(QStringLiteral("recon_metadata.json"))));
            EXPECT_TRUE(QDir(outOn.path()).entryList(QStringList{QStringLiteral("*.tif")}, QDir::Files).isEmpty());
        } else {
            EXPECT_TRUE(finResumed.ok);
            EXPECT_TRUE(finResumed.coverage.rotationAxisInsideRoi);
            EXPECT_GE(finResumed.coverage.txOverlapPx, minTxOverlapPx);
        }

        // 2) Offline path reopening the same completed runDir
        QTemporaryDir outOff;
        ASSERT_TRUE(outOff.isValid());
        IncrementalSessionOptions optsOff = optsOn;
        optsOff.exportOpts.outputDir = outOff.path();
        auto offlineSrc = std::make_shared<OfflineDatasetProjectionSource>();
        ASSERT_TRUE(offlineSrc->open(runDir.path(), &err)) << err.toStdString();
        LeapIncrementalReconSession offlineSess;
        ASSERT_TRUE(offlineSess.open(offlineSrc, roi, optsOff, &err)) << err.toStdString();
        const auto finOffline = offlineSess.finalizeAndVerify();
        EXPECT_EQ(finOffline.publishable, expectPublishable) << name.toStdString() << " offline err=" << finOffline.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_FALSE(finOffline.ok);
            EXPECT_FALSE(QFileInfo::exists(QDir(outOff.path()).filePath(QStringLiteral("recon_metadata.json"))));
        }
    };

    // Axis completely outside ROI: 39.5 +/- 44 = 83.5 / -4.5 -> MUST reject publish
    runTxCoverageCase(QStringLiteral("tx_axis_outside_pos22"), 142.0, 0.0, 0.0, /*expectPublishable=*/false);
    runTxCoverageCase(QStringLiteral("tx_axis_outside_neg22"), 98.0, 0.0, 0.0, /*expectPublishable=*/false);
    // +12 mm + 0.25 px residual -> overlap ~30.354 px < minTxOverlapPx=40 -> MUST reject publish
    runTxCoverageCase(QStringLiteral("tx_overlap_below_min40"), 132.0, +0.25, 40.0, /*expectPublishable=*/false);
    // Same +12 mm scan with legal minTxOverlapPx=25 -> MUST pass publish
    runTxCoverageCase(QStringLiteral("tx_overlap_legal_min25"), 132.0, +0.25, 25.0, /*expectPublishable=*/true);
}

TEST(CtReconStreaming, DetectorRoiBoundsAndOrientationWhitelistValidation) {
    // Fixed raw=86x52; for 0/180 deg rotated=86x52 (output 80x48 -> valid roiX in [0..6], roiY in [0..4]);
    // for 90/270 deg rotated=52x86 (output 48x80 -> valid roiX in [0..4], roiY in [0..6]).
    auto makeDetectorJson = [](int cwDeg, int roiX, int roiY, int roiW, int roiH, bool forceFloatCw = false) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0;
        g.sddMm = 400.0;
        g.detCols = roiW;
        g.detRows = roiH;
        g.pixelWidthMm = 1.0;
        g.pixelHeightMm = 1.0;
        g.uCorPx = 0.5 * static_cast<double>(roiW - 1);
        g.vCenterPx = 0.5 * static_cast<double>(roiH - 1);
        g.totalFrames = 8;
        g.projsPerTurn = 8;
        g.txOffset.enabled = true;
        g.txOffset.txCenterMm = 120.0;
        g.txOffset.txActualMm = 126.0;
        g.txOffset.txSignToDetectorU = +1;

        QJsonObject obj = buildCbctSessionJson(QStringLiteral("roi_val"), g, 8, 8, 360.0);
        QJsonObject geomObj = obj.value(QStringLiteral("geometry")).toObject();
        QJsonObject detObj = geomObj.value(QStringLiteral("detector")).toObject();
        const int rawW = 86, rawH = 52;
        detObj.insert(QStringLiteral("rawWidth"), rawW);
        detObj.insert(QStringLiteral("rawHeight"), rawH);
        if (forceFloatCw) {
            detObj.insert(QStringLiteral("clockwiseDegrees"), 45.5);
        } else {
            detObj.insert(QStringLiteral("clockwiseDegrees"), cwDeg);
        }
        detObj.insert(QStringLiteral("roi"), QJsonArray{roiX, roiY, roiW, roiH});

        // Compute consistent opticalPrincipalPointRawPx for the given (cwDeg, roiX, roiY)
        const double uOut = g.uCorPx;
        const double vOut = g.vCenterPx;
        const double uRot = uOut + static_cast<double>(roiX);
        const double vRot = vOut + static_cast<double>(roiY);
        const double rw = static_cast<double>(rawW - 1);
        const double rh = static_cast<double>(rawH - 1);
        double uRaw = uRot, vRaw = vRot;
        const int turns = ((cwDeg / 90) % 4 + 4) % 4;
        if (turns == 1) { uRaw = vRot; vRaw = rh - uRot; }
        else if (turns == 2) { uRaw = rw - uRot; vRaw = rh - vRot; }
        else if (turns == 3) { uRaw = rw - vRot; vRaw = uRot; }
        detObj.insert(QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{uRaw, vRaw});
        detObj.insert(QStringLiteral("principalPointOutputPx"), QJsonArray{uOut, vOut});
        geomObj.insert(QStringLiteral("detector"), detObj);
        obj.insert(QStringLiteral("geometry"), geomObj);
        return obj;
    };

    auto checkOpen = [&](const QJsonObject &sessObj, bool expectValid, const char *label) {
        QTemporaryDir d;
        ASSERT_TRUE(d.isValid());
        SessionWriterHelper w;
        w.runDir = d.path();
        w.writeSessionJson(sessObj);
        QString errOn, errOff;
        CommittedStreamProjectionSource onSrc;
        OfflineDatasetProjectionSource offSrc;
        EXPECT_EQ(onSrc.open(d.path(), &errOn), expectValid) << label << " onErr=" << errOn.toStdString();
        EXPECT_EQ(offSrc.open(d.path(), &errOff), expectValid) << label << " offErr=" << errOff.toStdString();
    };

    // Valid all-4-corner edge-touching ROIs for 0, 90, 180, 270 deg
    for (int cw : {0, 180}) {
        checkOpen(makeDetectorJson(cw, 0, 0, 80, 48), true, "0/180 top-left");
        checkOpen(makeDetectorJson(cw, 6, 0, 80, 48), true, "0/180 top-right");
        checkOpen(makeDetectorJson(cw, 0, 4, 80, 48), true, "0/180 bottom-left");
        checkOpen(makeDetectorJson(cw, 6, 4, 80, 48), true, "0/180 bottom-right");
        // 1 px out-of-bounds in every direction
        checkOpen(makeDetectorJson(cw, -1, 2, 80, 48), false, "0/180 left OOB -1");
        checkOpen(makeDetectorJson(cw, 7, 2, 80, 48), false, "0/180 right OOB +1");
        checkOpen(makeDetectorJson(cw, 2, -1, 80, 48), false, "0/180 top OOB -1");
        checkOpen(makeDetectorJson(cw, 2, 5, 80, 48), false, "0/180 bottom OOB +1");
    }
    for (int cw : {90, 270}) {
        // After 90/270 swap, bounds are 52x86; ROI 48x80 touches edges at x=0/4, y=0/6
        checkOpen(makeDetectorJson(cw, 0, 0, 48, 80), true, "90/270 top-left");
        checkOpen(makeDetectorJson(cw, 4, 0, 48, 80), true, "90/270 top-right");
        checkOpen(makeDetectorJson(cw, 0, 6, 48, 80), true, "90/270 bottom-left");
        checkOpen(makeDetectorJson(cw, 4, 6, 48, 80), true, "90/270 bottom-right");
        // 1 px out-of-bounds after swap (including unswapped 80x48!)
        checkOpen(makeDetectorJson(cw, -1, 2, 48, 80), false, "90/270 left OOB -1");
        checkOpen(makeDetectorJson(cw, 5, 2, 48, 80), false, "90/270 right OOB +1");
        checkOpen(makeDetectorJson(cw, 2, -1, 48, 80), false, "90/270 top OOB -1");
        checkOpen(makeDetectorJson(cw, 2, 7, 48, 80), false, "90/270 bottom OOB +1");
        checkOpen(makeDetectorJson(cw, 0, 0, 80, 48), false, "90/270 unswapped width OOB");
    }
    // Invalid clockwiseDegrees whitelist & integer overflow guard
    checkOpen(makeDetectorJson(45, 0, 0, 80, 48), false, "cw=45 invalid");
    checkOpen(makeDetectorJson(-90, 0, 0, 80, 48), false, "cw=-90 invalid");
    checkOpen(makeDetectorJson(360, 0, 0, 80, 48), false, "cw=360 invalid");
    checkOpen(makeDetectorJson(45, 0, 0, 80, 48, /*forceFloatCw=*/true), false, "cw=45.5 invalid");
    checkOpen(makeDetectorJson(0, std::numeric_limits<int>::max(), 0, 80, 48), false, "roiX INT_MAX overflow");

    // Silent wrap-to-0 / toInt(0) fallback regressions (PR #21 review 6534262146 #3)
    auto mutateDetField = [&](const QString &key, const QJsonValue &val) {
        QJsonObject obj = makeDetectorJson(0, 0, 2, 80, 48);
        QJsonObject gObj = obj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dObj = gObj.value(QStringLiteral("detector")).toObject();
        dObj.insert(key, val);
        gObj.insert(QStringLiteral("detector"), dObj);
        obj.insert(QStringLiteral("geometry"), gObj);
        return obj;
    };
    checkOpen(makeDetectorJson(0, 0, 2, 80, 48), true, "baseline roi=[0,2,80,48]");
    checkOpen(mutateDetField(QStringLiteral("clockwiseDegrees"), 4294967296.0), false, "cw=2^32 wrap-to-0");
    checkOpen(mutateDetField(QStringLiteral("clockwiseDegrees"), QStringLiteral("0")), false, "cw=string");
    checkOpen(mutateDetField(QStringLiteral("clockwiseDegrees"), QJsonValue::Null), false, "cw=explicit null");
    {
        // Legacy omission of clockwiseDegrees key (distinct from explicit JSON null) defaults cleanly to 0 deg
        QJsonObject obj = makeDetectorJson(0, 0, 2, 80, 48);
        QJsonObject gObj = obj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dObj = gObj.value(QStringLiteral("detector")).toObject();
        dObj.remove(QStringLiteral("clockwiseDegrees"));
        gObj.insert(QStringLiteral("detector"), dObj);
        obj.insert(QStringLiteral("geometry"), gObj);
        checkOpen(obj, true, "cw key omitted legacy default 0");
    }
    checkOpen(mutateDetField(QStringLiteral("roi"), QJsonArray{-0.5, 2, 80, 48}), false, "roi[0]=-0.5 fractional");
    checkOpen(mutateDetField(QStringLiteral("roi"), QJsonArray{2147483648.0, 2, 80, 48}), false, "roi[0]=2^31 overflow");
    checkOpen(mutateDetField(QStringLiteral("roi"), QJsonArray{QStringLiteral("-1"), 2, 80, 48}), false, "roi[0]=string -1");
    checkOpen(mutateDetField(QStringLiteral("roi"), QJsonArray{QJsonValue::Null, 2, 80, 48}), false, "roi[0]=null");
    checkOpen(mutateDetField(QStringLiteral("roi"), QJsonArray{0, QStringLiteral("2"), 80, 48}), false, "roi[1]=string");
}

TEST(CtReconStreaming, DisjointRoiOutsideImagedFovBlockedWhilePartialAndAirScanAllowed) {
    const int nViews = 60;
    const ReconRoiBox normalRoi{-22.0, 22.0, -22.0, 22.0, -4.0, 4.0};
    const double voxW = 0.5, voxH = 0.5;
    const int nx = normalRoi.nx(voxW), ny = normalRoi.ny(voxW), nz = normalRoi.nz(voxH);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, normalRoi.xMinMm, normalRoi.yMinMm, normalRoi.zMinMm,
                                                              voxW, voxH, 19.0, 8.0, -4.0);
    LeapReconBackend leap(/*forceCpu=*/true);

    ReconGeometry g;
    g.modality = ReconModality::ConeBeam;
    g.sodMm = 200.0;
    g.sddMm = 400.0;
    g.detCols = 80;
    g.detRows = 48;
    g.pixelWidthMm = 1.0;
    g.pixelHeightMm = 1.0;
    g.voxelWidthMm = voxW;
    g.voxelHeightMm = voxH;
    g.uCorPx = 39.5;
    g.vCenterPx = 23.5;
    g.totalFrames = nViews;
    g.projsPerTurn = nViews;
    g.angularSpanDeg = 360.0;
    g.txOffset.enabled = true;
    g.txOffset.txCenterMm = 120.0;
    g.txOffset.txActualMm = 126.0; // +6 mm -> valid overlap ~54.734 px, valid Z [-10.245, +10.245] mm
    g.txOffset.txSignToDetectorU = +1;
    g.offsetScan = true;

    const ForwardProjectResult fp = leap.forwardProjectVolume(g, normalRoi, phantom, HardwareProfile::CpuOnly);
    ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();
    const std::size_t frameN = static_cast<std::size_t>(g.detRows) * g.detCols;
    const std::vector<double> angles = g.effectiveAnglesDeg();

    auto writeCompletedRun = [&](const QString &dirPath, const QString &runId, bool allZeroAirScan) {
        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(buildCbctSessionJson(runId, g, nViews, nViews, 360.0));
        const std::vector<float> zeroFrame(frameN, 0.0f);
        for (int i = 0; i < nViews; ++i) {
            const std::vector<float> f = allZeroAirScan
                                             ? zeroFrame
                                             : std::vector<float>(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                                                  fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, angles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, g.txOffset.txActualMm);
        }
        w.writeFinalJson(QStringLiteral("Completed"), nViews, true);
    };

    QTemporaryDir runDir, airRunDir;
    ASSERT_TRUE(runDir.isValid() && airRunDir.isValid());
    writeCompletedRun(runDir.path(), QStringLiteral("tx_roi_fov_obj"), /*allZeroAirScan=*/false);
    writeCompletedRun(airRunDir.path(), QStringLiteral("tx_roi_fov_air"), /*allZeroAirScan=*/true);

    auto testRoiCase = [&](const QString &srcDir, const ReconRoiBox &reqRoi, bool expectPublishable,
                           const char *label, bool allowZeroRay = false) {
        QTemporaryDir outOn, outOff;
        ASSERT_TRUE(outOn.isValid() && outOff.isValid());
        IncrementalSessionOptions optsOn;
        optsOn.hardwareProfile = HardwareProfile::CpuOnly;
        optsOn.allowZeroRayUncoveredSlices = allowZeroRay;
        optsOn.exportOpts.outputDir = outOn.path();
        optsOn.exportOpts.filePrefix = QString::fromLatin1(label);
        optsOn.exportOpts.bitDepth = OutputBitDepth::UInt16;

        QString err;
        // Online + pause/resume path
        auto onSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(onSrc->open(srcDir, &err)) << label << ": " << err.toStdString();
        LeapIncrementalReconSession onSess;
        ASSERT_TRUE(onSess.open(onSrc, reqRoi, optsOn, &err)) << label << ": " << err.toStdString();
        ASSERT_TRUE(onSess.stepIncremental().ok);
        onSess.requestPause(QStringLiteral("resume-check"));
        ASSERT_TRUE(onSess.stepIncremental().ok);
        auto resSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(resSrc->open(srcDir, &err));
        LeapIncrementalReconSession resSess;
        ASSERT_TRUE(resSess.open(resSrc, reqRoi, optsOn, &err));
        const auto finOn = resSess.finalizeAndVerify();
        EXPECT_EQ(finOn.publishable, expectPublishable) << label << " onErr=" << finOn.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_FALSE(finOn.ok);
            EXPECT_FALSE(QFileInfo::exists(QDir(outOn.path()).filePath(QStringLiteral("recon_metadata.json"))));
            EXPECT_TRUE(QDir(outOn.path()).entryList(QStringList{QStringLiteral("*.tif")}, QDir::Files).isEmpty());
        } else {
            EXPECT_TRUE(finOn.ok);
        }

        // Offline path
        IncrementalSessionOptions optsOff = optsOn;
        optsOff.exportOpts.outputDir = outOff.path();
        auto offSrc = std::make_shared<OfflineDatasetProjectionSource>();
        ASSERT_TRUE(offSrc->open(srcDir, &err));
        LeapIncrementalReconSession offSess;
        ASSERT_TRUE(offSess.open(offSrc, reqRoi, optsOff, &err));
        const auto finOff = offSess.finalizeAndVerify();
        EXPECT_EQ(finOff.publishable, expectPublishable) << label << " offErr=" << finOff.errorText.toStdString();
    };

    // Completely disjoint Z (+50..+58 mm and -58..-50 mm) and disjoint XY -> MUST ALWAYS reject (even if allowZeroRay=true)
    testRoiCase(runDir.path(), {-22.0, 22.0, -22.0, 22.0, 50.0, 58.0}, false, "disjoint_z_pos", true);
    testRoiCase(runDir.path(), {-22.0, 22.0, -22.0, 22.0, -58.0, -50.0}, false, "disjoint_z_neg", true);
    testRoiCase(runDir.path(), {50.0, 60.0, -4.0, 4.0, -4.0, 4.0}, false, "disjoint_xy", true);
    // Small near-axis boxes outside tight local cone reach (~12.17 mm for XY=[-2,2]) -> MUST reject (PR #21 review 6534591624 #2)
    testRoiCase(runDir.path(), {-2.0, 2.0, -2.0, 2.0, 12.5, 16.5}, false, "near_axis_disjoint_z_pos", true);
    testRoiCase(runDir.path(), {-2.0, 2.0, -2.0, 2.0, -16.5, -12.5}, false, "near_axis_disjoint_z_neg", true);
    // ROIs containing whole zero-ray slices (Z=[10,14] has slices 5..8 > 12.17 mm; Z=[8,16] has slices > 13.56 mm) ->
    // BLOCKED by default against silent official publish, ALLOWED only when explicitly confirmed (allowZeroRay=true)!
    testRoiCase(runDir.path(), {-2.0, 2.0, -2.0, 2.0, 10.0, 14.0}, false, "near_axis_zero_ray_blocked", false);
    testRoiCase(runDir.path(), {-2.0, 2.0, -2.0, 2.0, 10.0, 14.0}, true, "near_axis_zero_ray_confirmed", true);
    testRoiCase(runDir.path(), {-22.0, 22.0, -22.0, 22.0, 8.0, 16.0}, false, "partial_z_zero_ray_blocked", false);
    testRoiCase(runDir.path(), {-22.0, 22.0, -22.0, 22.0, 8.0, 16.0}, true, "partial_z_zero_ray_confirmed", true);
    // True cone-beam partial edge coverage (Z=[8,13.0] is beyond zValidMax=10.245 mm yet every slice has rays <= 13.56 mm),
    // near-axis control, normal ROI, and air scan -> MUST pass by default!
    testRoiCase(runDir.path(), {-22.0, 22.0, -22.0, 22.0, 8.0, 13.0}, true, "cone_edge_partial_all_slices_hit", false);
    testRoiCase(runDir.path(), {-2.0, 2.0, -2.0, 2.0, -2.0, 2.0}, true, "near_axis_control", false);
    testRoiCase(runDir.path(), normalRoi, true, "normal_fov", false);
    testRoiCase(airRunDir.path(), normalRoi, true, "legitimate_air_scan", false);
}

TEST(CtReconStreaming, HelicalDirectedZCoverageFirstFrameAndMidpointUpDown) {
    const int projsPerTurn = 48;
    const int totalFrames = 96;
    const double pitchMm = 20.0;
    const double dzStep = pitchMm / static_cast<double>(projsPerTurn);
    const int detCols = 64, detRows = 48;
    const double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5;
    const double szOrigin = 50.0, dzOrigin = 65.0;

    std::vector<std::vector<float>> cylViews(static_cast<std::size_t>(totalFrames),
                                             std::vector<float>(static_cast<std::size_t>(detRows) * detCols, 0.0f));
    const std::vector<float> zeroFrame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
    for (int k = 0; k < totalFrames; ++k) {
        for (int r = 0; r < detRows; ++r) {
            for (int c = 0; c < detCols; ++c) {
                const double u = (static_cast<double>(c) - 31.5) * psize;
                const double s = sod * u / std::sqrt(sdd * sdd + u * u);
                if (std::abs(s) < 12.0) {
                    const double chord = 2.0 * std::sqrt(12.0 * 12.0 - s * s);
                    cylViews[static_cast<std::size_t>(k)][static_cast<std::size_t>(r) * detCols + c] =
                        static_cast<float>(0.025 * chord);
                }
            }
        }
    }

    auto makeHelicalRun = [&](const QString &dirPath, const QString &runId,
                              const QString &dirStr, const QString &refStr, bool airOnly) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), dirStr);
        helObj.insert(QStringLiteral("zReferenceConvention"), refStr);
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), 1);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod;
        g.sddMm = sdd;
        g.detCols = detCols;
        g.detRows = detRows;
        g.pixelWidthMm = psize;
        g.pixelHeightMm = psize;
        g.voxelWidthMm = vox;
        g.voxelHeightMm = vox;
        g.uCorPx = 31.5;
        g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        const double sign = (dirStr == QStringLiteral("Upward")) ? 1.0 : -1.0;
        for (int k = 0; k < totalFrames; ++k) {
            const double ang = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double sz = szOrigin + sign * dzStep * static_cast<double>(k);
            const double dz = dzOrigin + sign * dzStep * static_cast<double>(k);
            w.appendProjectionFloat32Raw(k + 1, airOnly ? zeroFrame : cylViews[static_cast<std::size_t>(k)],
                                         detCols, detRows, ang, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    auto verifyHelicalCase = [&](const QString &srcDir, const ReconRoiBox &roi,
                                 bool expectPublishable, double expectCenterMu, const char *label) {
        QTemporaryDir outOn, outOff;
        ASSERT_TRUE(outOn.isValid() && outOff.isValid());
        IncrementalSessionOptions optsOn;
        optsOn.hardwareProfile = HardwareProfile::CpuOnly;
        optsOn.exportOpts.outputDir = outOn.path();
        optsOn.exportOpts.filePrefix = QString::fromLatin1(label);
        optsOn.exportOpts.bitDepth = OutputBitDepth::UInt16;

        QString err;
        // Online + pause/resume path
        auto onSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(onSrc->open(srcDir, &err)) << label << ": " << err.toStdString();
        HelicalIncrementalReconSession onSess;
        ASSERT_TRUE(onSess.open(onSrc, roi, optsOn, &err)) << label << ": " << err.toStdString();
        ASSERT_TRUE(onSess.stepIncremental().ok);
        onSess.requestPause(QStringLiteral("hel-resume"));
        ASSERT_TRUE(onSess.stepIncremental().ok);

        auto resSrc = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(resSrc->open(srcDir, &err));
        HelicalIncrementalReconSession resSess;
        ASSERT_TRUE(resSess.open(resSrc, roi, optsOn, &err));
        const auto finOn = resSess.finalizeAndVerify();
        EXPECT_EQ(finOn.publishable, expectPublishable) << label << " onErr=" << finOn.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_FALSE(finOn.ok);
            EXPECT_FALSE(QFileInfo::exists(QDir(outOn.path()).filePath(QStringLiteral("recon_metadata.json"))));
            EXPECT_TRUE(QDir(outOn.path()).entryList(QStringList{QStringLiteral("*.tif")}, QDir::Files).isEmpty());
        } else {
            EXPECT_TRUE(finOn.ok);
            if (expectCenterMu > 0.0) {
                std::vector<float> midSlice;
                ASSERT_TRUE(resSess.copySliceFloat32(resSess.volumeNz() / 2, &midSlice));
                const int nx = roi.nx(vox), ny = roi.ny(vox);
                const float cVal = midSlice[static_cast<std::size_t>(ny / 2) * nx + (nx / 2)];
                EXPECT_NEAR(cVal, expectCenterMu, 0.003) << label;
            }
        }

        // Offline path
        IncrementalSessionOptions optsOff = optsOn;
        optsOff.exportOpts.outputDir = outOff.path();
        auto offSrc = std::make_shared<OfflineDatasetProjectionSource>();
        ASSERT_TRUE(offSrc->open(srcDir, &err));
        HelicalIncrementalReconSession offSess;
        ASSERT_TRUE(offSess.open(offSrc, roi, optsOff, &err));
        const auto finOff = offSess.finalizeAndVerify();
        EXPECT_EQ(finOff.publishable, expectPublishable) << label << " offErr=" << finOff.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_FALSE(finOff.ok);
            EXPECT_FALSE(QFileInfo::exists(QDir(outOff.path()).filePath(QStringLiteral("recon_metadata.json"))));
        }
    };

    QTemporaryDir dFirstDown, dFirstDownAir, dFirstUp, dMidUp, dMidDown;
    ASSERT_TRUE(dFirstDown.isValid() && dFirstDownAir.isValid() && dFirstUp.isValid() &&
                dMidUp.isValid() && dMidDown.isValid());
    makeHelicalRun(dFirstDown.path(), QStringLiteral("hel_ff_down"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), false);
    makeHelicalRun(dFirstDownAir.path(), QStringLiteral("hel_ff_down_air"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), true);
    makeHelicalRun(dFirstUp.path(), QStringLiteral("hel_ff_up"), QStringLiteral("Upward"), QStringLiteral("FirstFrame"), false);
    makeHelicalRun(dMidUp.path(), QStringLiteral("hel_mid_up"), QStringLiteral("Upward"), QStringLiteral("Midpoint"), false);
    makeHelicalRun(dMidDown.path(), QStringLiteral("hel_mid_down"), QStringLiteral("Downward"), QStringLiteral("Midpoint"), false);

    // Verify coverage bounds explicitly for FirstFrame + Downward (must lie in negative Z)
    {
        CommittedStreamProjectionSource src;
        QString err;
        ASSERT_TRUE(src.open(dFirstDown.path(), &err)) << err.toStdString();
        const RoiValidReconCoverage cov = computeRoiValidReconCoverage(src.header());
        EXPECT_TRUE(cov.valid);
        EXPECT_LT(cov.zValidMaxMm, 0.0);
        EXPECT_LT(cov.zValidMinMm, cov.zValidMaxMm);
        EXPECT_NEAR(cov.zValidMinMm, -33.917, 0.5);
        EXPECT_NEAR(cov.zValidMaxMm, -5.667, 0.5);
    }

    // FirstFrame + Downward: negative Z=[-24,-14] valid (center ~0.025), positive Z=[+14,+24] disjoint -> blocked, air scan allowed
    verifyHelicalCase(dFirstDown.path(), {-15.0, 15.0, -15.0, 15.0, -24.0, -14.0}, true, 0.025, "ff_down_valid_neg");
    verifyHelicalCase(dFirstDown.path(), {-15.0, 15.0, -15.0, 15.0, 14.0, 24.0}, false, 0.0, "ff_down_disjoint_pos");
    verifyHelicalCase(dFirstDownAir.path(), {-15.0, 15.0, -15.0, 15.0, -24.0, -14.0}, true, 0.0, "ff_down_air_neg");

    // FirstFrame + Upward: positive Z=[+14,+24] valid (center ~0.025), negative Z=[-24,-14] disjoint -> blocked
    verifyHelicalCase(dFirstUp.path(), {-15.0, 15.0, -15.0, 15.0, 14.0, 24.0}, true, 0.025, "ff_up_valid_pos");
    verifyHelicalCase(dFirstUp.path(), {-15.0, 15.0, -15.0, 15.0, -24.0, -14.0}, false, 0.0, "ff_up_disjoint_neg");

    // Midpoint + Upward / Downward: center Z=[-5,+5] valid for both (center ~0.025), out-of-range Z=[+40,+50] / [-50,-40] blocked
    verifyHelicalCase(dMidUp.path(), {-15.0, 15.0, -15.0, 15.0, -5.0, 5.0}, true, 0.025, "mid_up_valid");
    verifyHelicalCase(dMidDown.path(), {-15.0, 15.0, -15.0, 15.0, -5.0, 5.0}, true, 0.025, "mid_down_valid");
    verifyHelicalCase(dMidDown.path(), {-15.0, 15.0, -15.0, 15.0, 40.0, 50.0}, false, 0.0, "mid_down_disjoint_pos");
    verifyHelicalCase(dMidDown.path(), {-15.0, 15.0, -15.0, 15.0, -50.0, -40.0}, false, 0.0, "mid_down_disjoint_neg");
}

TEST(CtReconStreaming, HelicalMeasuredSzTrajectoryStallReverseShortTravelAndSignPublishGate) {
    const int projsPerTurn = 48;
    const int totalFrames = 96;
    const double pitchMm = 20.0;
    const double dzStep = pitchMm / static_cast<double>(projsPerTurn);
    const int detCols = 64, detRows = 48;
    const double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5;
    const double szOrigin = 50.0, dzOrigin = 65.0;

    std::vector<std::vector<float>> cylViews(static_cast<std::size_t>(totalFrames),
                                             std::vector<float>(static_cast<std::size_t>(detRows) * detCols, 0.0f));
    const std::vector<float> zeroFrame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
    for (int k = 0; k < totalFrames; ++k) {
        for (int r = 0; r < detRows; ++r) {
            for (int c = 0; c < detCols; ++c) {
                const double u = (static_cast<double>(c) - 31.5) * psize;
                const double s = sod * u / std::sqrt(sdd * sdd + u * u);
                if (std::abs(s) < 12.0) {
                    const double chord = 2.0 * std::sqrt(12.0 * 12.0 - s * s);
                    cylViews[static_cast<std::size_t>(k)][static_cast<std::size_t>(r) * detCols + c] =
                        static_cast<float>(0.025 * chord);
                }
            }
        }
    }

    auto makeMeasuredRun = [&](const QString &dirPath, const QString &runId,
                               const QString &dirStr, const QString &refStr,
                               int szSign, double qScale, double szStartOffsetMm,
                               double jitterAmpMm, bool airOnly) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), dirStr);
        helObj.insert(QStringLiteral("zReferenceConvention"), refStr);
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), szSign);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod;
        g.sddMm = sdd;
        g.detCols = detCols;
        g.detRows = detRows;
        g.pixelWidthMm = psize;
        g.pixelHeightMm = psize;
        g.voxelWidthMm = vox;
        g.voxelHeightMm = vox;
        g.uCorPx = 31.5;
        g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        for (int k = 0; k < totalFrames; ++k) {
            const double ang = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double jitter = (jitterAmpMm > 0.0) ? (jitterAmpMm * ((k % 2 == 0) ? 1.0 : -1.0)) : 0.0;
            const double sz = szOrigin + szStartOffsetMm + qScale * dzStep * static_cast<double>(k) + jitter;
            const double dz = dzOrigin + szStartOffsetMm + qScale * dzStep * static_cast<double>(k) + jitter;
            w.appendProjectionFloat32Raw(k + 1, airOnly ? zeroFrame : cylViews[static_cast<std::size_t>(k)],
                                         detCols, detRows, ang, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    // Exercises all 3 execution paths: online (no-pause), paused/resumed, and offline,
    // plus verifies preview remains available prior to finalize even when official publish is blocked.
    auto verifyAllThreePaths = [&](const QString &srcDir, const ReconRoiBox &roi,
                                   bool expectPublishable, double expectCenterMu,
                                   const char *expectErrSubstr, const char *label) {
        QTemporaryDir outDirect, outResumed, outOffline;
        ASSERT_TRUE(outDirect.isValid() && outResumed.isValid() && outOffline.isValid());
        IncrementalSessionOptions baseOpts;
        baseOpts.hardwareProfile = HardwareProfile::CpuOnly;
        baseOpts.exportOpts.filePrefix = QString::fromLatin1(label);
        baseOpts.exportOpts.bitDepth = OutputBitDepth::UInt16;

        const auto checkResult = [&](const IncrementalFinalizeResult &fin, const QString &outDir, const char *mode) {
            EXPECT_EQ(fin.publishable, expectPublishable) << label << " [" << mode << "] err=" << fin.errorText.toStdString();
            EXPECT_TRUE(fin.coverage.hasMeasuredHelicalZ) << label << " [" << mode << "]";
            if (!expectPublishable) {
                EXPECT_FALSE(fin.ok) << label << " [" << mode << "]";
                EXPECT_EQ(fin.state, SessionRunState::Failed) << label << " [" << mode << "]";
                EXPECT_TRUE(fin.errorText.contains(QStringLiteral("planned Z"))) << label << " [" << mode << "] " << fin.errorText.toStdString();
                EXPECT_TRUE(fin.errorText.contains(QStringLiteral("measured Z"))) << label << " [" << mode << "] " << fin.errorText.toStdString();
                if (expectErrSubstr && expectErrSubstr[0] != '\0') {
                    EXPECT_TRUE(fin.errorText.contains(QString::fromLatin1(expectErrSubstr)))
                        << label << " [" << mode << "] " << fin.errorText.toStdString();
                }
                EXPECT_FALSE(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("recon_metadata.json")))) << label << " [" << mode << "]";
                EXPECT_TRUE(QDir(outDir).entryList(QStringList{QStringLiteral("*.tif")}, QDir::Files).isEmpty()) << label << " [" << mode << "]";
            } else {
                EXPECT_TRUE(fin.ok) << label << " [" << mode << "] err=" << fin.errorText.toStdString();
                EXPECT_TRUE(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("recon_metadata.json")))) << label << " [" << mode << "]";
            }
        };

        QString err;
        // 1) Online (no-pause) path + preview check before finalize
        {
            IncrementalSessionOptions opts = baseOpts;
            opts.exportOpts.outputDir = outDirect.path();
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(srcDir, &err)) << label << ": " << err.toStdString();
            HelicalIncrementalReconSession sess;
            ASSERT_TRUE(sess.open(src, roi, opts, &err)) << label << ": " << err.toStdString();
            ASSERT_TRUE(sess.stepIncremental().ok) << label;
            const auto prev = sess.getPreviewSlice(0.5 * (roi.zMinMm + roi.zMaxMm));
            EXPECT_TRUE(prev.ok) << label << " previewErr=" << prev.errorText.toStdString();
            const auto fin = sess.finalizeAndVerify();
            checkResult(fin, outDirect.path(), "online");
            if (expectPublishable && expectCenterMu > 0.0) {
                std::vector<float> mid;
                ASSERT_TRUE(sess.copySliceFloat32(sess.volumeNz() / 2, &mid));
                const int nx = roi.nx(vox), ny = roi.ny(vox);
                EXPECT_NEAR(mid[static_cast<std::size_t>(ny / 2) * nx + (nx / 2)], expectCenterMu, 0.003) << label;
            }
        }
        // 2) Online pause + resume path
        {
            IncrementalSessionOptions opts = baseOpts;
            opts.exportOpts.outputDir = outResumed.path();
            auto src1 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src1->open(srcDir, &err));
            HelicalIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(src1, roi, opts, &err));
            ASSERT_TRUE(s1.stepIncremental().ok);
            s1.requestPause(QStringLiteral("pause-check"));
            ASSERT_TRUE(s1.stepIncremental().ok);

            auto src2 = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src2->open(srcDir, &err));
            HelicalIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(src2, roi, opts, &err));
            const auto fin = s2.finalizeAndVerify();
            checkResult(fin, outResumed.path(), "resumed");
        }
        // 3) Offline v1 path
        {
            IncrementalSessionOptions opts = baseOpts;
            opts.exportOpts.outputDir = outOffline.path();
            auto src = std::make_shared<OfflineDatasetProjectionSource>();
            ASSERT_TRUE(src->open(srcDir, &err));
            HelicalIncrementalReconSession sess;
            ASSERT_TRUE(sess.open(src, roi, opts, &err));
            const auto fin = sess.finalizeAndVerify();
            checkResult(fin, outOffline.path(), "offline");
        }
    };

    const ReconRoiBox negRoi{-15.0, 15.0, -15.0, 15.0, -24.0, -14.0};
    const ReconRoiBox posRoi{-15.0, 15.0, -15.0, 15.0, 14.0, 24.0};
    const ReconRoiBox midRoi{-15.0, 15.0, -15.0, 15.0, -5.0, 5.0};

    QTemporaryDir dRev, dStall, dShort, dShiftedOut, dNormJitter, dAirOk;
    QTemporaryDir dSignNegOk, dSignNegRev, dSignNegStall, dUpOk, dUpRev, dMidDownOk, dMidDownStall;
    ASSERT_TRUE(dRev.isValid() && dStall.isValid() && dShort.isValid() && dShiftedOut.isValid() &&
                dNormJitter.isValid() && dAirOk.isValid() && dSignNegOk.isValid() &&
                dSignNegRev.isValid() && dSignNegStall.isValid() && dUpOk.isValid() &&
                dUpRev.isValid() && dMidDownOk.isValid() && dMidDownStall.isValid());

    // Exact repros from PR #21 review 6535276292 (FirstFrame + Downward, szSign=+1, ROI Z=[-24,-14]):
    // q=+1 (reversed), q=0 (stalled), q=-0.01 (-0.3958 mm severely under-traveled), plus shifted-out non-intersecting Z
    makeMeasuredRun(dRev.path(), QStringLiteral("hel_m_rev"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, +1.0, 0.0, 0.0, false);
    makeMeasuredRun(dStall.path(), QStringLiteral("hel_m_stall"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, 0.0, 0.0, 0.0, false);
    makeMeasuredRun(dShort.path(), QStringLiteral("hel_m_short"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, -0.01, 0.0, 0.0, false);
    makeMeasuredRun(dShiftedOut.path(), QStringLiteral("hel_m_shift"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, -1.0, -50.0, 0.0, false);
    // Normal downward with ±0.02 mm measurement jitter & legitimate all-zero air scan -> MUST pass
    makeMeasuredRun(dNormJitter.path(), QStringLiteral("hel_m_ok_jit"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, -1.0, 0.0, 0.02, false);
    makeMeasuredRun(dAirOk.path(), QStringLiteral("hel_m_air"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), +1, -1.0, 0.0, 0.02, true);

    // szToObjectZSign = -1 with inverted mechanical motion: q=+1 moves -Z (valid Downward), q=-1 is reversed, q=0 stalled
    makeMeasuredRun(dSignNegOk.path(), QStringLiteral("hel_sn_ok"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), -1, +1.0, 0.0, 0.02, false);
    makeMeasuredRun(dSignNegRev.path(), QStringLiteral("hel_sn_rev"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), -1, -1.0, 0.0, 0.0, false);
    makeMeasuredRun(dSignNegStall.path(), QStringLiteral("hel_sn_stall"), QStringLiteral("Downward"), QStringLiteral("FirstFrame"), -1, 0.0, 0.0, 0.0, false);

    // Upward + FirstFrame (normal & reversed) and Downward + Midpoint (normal & stalled)
    makeMeasuredRun(dUpOk.path(), QStringLiteral("hel_up_ok"), QStringLiteral("Upward"), QStringLiteral("FirstFrame"), +1, +1.0, 0.0, 0.02, false);
    makeMeasuredRun(dUpRev.path(), QStringLiteral("hel_up_rev"), QStringLiteral("Upward"), QStringLiteral("FirstFrame"), +1, -1.0, 0.0, 0.0, false);
    makeMeasuredRun(dMidDownOk.path(), QStringLiteral("hel_md_ok"), QStringLiteral("Downward"), QStringLiteral("Midpoint"), +1, -1.0, 0.0, 0.02, false);
    makeMeasuredRun(dMidDownStall.path(), QStringLiteral("hel_md_stall"), QStringLiteral("Downward"), QStringLiteral("Midpoint"), +1, 0.0, 0.0, 0.0, false);

    verifyAllThreePaths(dRev.path(), negRoi, false, 0.0, "reversed", "ff_down_reversed");
    verifyAllThreePaths(dStall.path(), negRoi, false, 0.0, "stalled", "ff_down_stalled");
    verifyAllThreePaths(dShort.path(), negRoi, false, 0.0, "stalled", "ff_down_short_travel");
    verifyAllThreePaths(dShiftedOut.path(), negRoi, false, 0.0, "does not intersect", "ff_down_shifted_disjoint");
    verifyAllThreePaths(dNormJitter.path(), negRoi, true, 0.025, nullptr, "ff_down_normal_jitter");
    verifyAllThreePaths(dAirOk.path(), negRoi, true, 0.0, nullptr, "ff_down_air_scan");

    verifyAllThreePaths(dSignNegOk.path(), negRoi, true, 0.025, nullptr, "sign_neg_down_valid");
    verifyAllThreePaths(dSignNegRev.path(), negRoi, false, 0.0, "reversed", "sign_neg_down_reversed");
    verifyAllThreePaths(dSignNegStall.path(), negRoi, false, 0.0, "stalled", "sign_neg_down_stalled");

    verifyAllThreePaths(dUpOk.path(), posRoi, true, 0.025, nullptr, "ff_up_valid");
    verifyAllThreePaths(dUpRev.path(), posRoi, false, 0.0, "reversed", "ff_up_reversed");
    verifyAllThreePaths(dMidDownOk.path(), midRoi, true, 0.025, nullptr, "mid_down_valid");
    verifyAllThreePaths(dMidDownStall.path(), midRoi, false, 0.0, "stalled", "mid_down_stalled");

    // PR #21 review 6536628144 + 6536963452:
    // - Freeze-then-jump trajectories (48/48 step jump & 95/1 end jump)
    // - Mid-scan stall without giant jump
    // - Mid-scan sustained chronological reversal returning to planned endpoint (HP1)
    // - 20% axial travel / effective pitch mismatch with no positive PI-complete window (HP2)
    // - Sinusoidal jitter f(k)=k+0.06*sin(0.5k), legitimate partial-overlap ROI & air scan
    // Tested across Downward/Upward, szToObjectZSign=±1, online/resumed/offline paths.
    auto makeCustomDirFRun = [&](const QString &dirPath, const QString &runId,
                                 const QString &dirStr, int szSign,
                                 bool airOnly, const std::function<double(int)> &fOfK) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), dirStr);
        helObj.insert(QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame"));
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), szSign);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod; g.sddMm = sdd; g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = 31.5; g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        const double dirSign = (dirStr == QStringLiteral("Upward")) ? 1.0 : -1.0;
        for (int k = 0; k < totalFrames; ++k) {
            const double ang = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double fk = fOfK(k);
            const double sz = szOrigin + dirSign * static_cast<double>(szSign) * fk * dzStep;
            const double dz = dzOrigin + dirSign * static_cast<double>(szSign) * fk * dzStep;
            w.appendProjectionFloat32Raw(k + 1, airOnly ? zeroFrame : cylViews[static_cast<std::size_t>(k)],
                                         detCols, detRows, ang, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    const auto fMidReversal = [](int k) -> double {
        if (k <= 39) return static_cast<double>(k);
        if (k <= 51) return static_cast<double>(78 - k);
        return 27.0 + 68.0 * static_cast<double>(k - 51) / 44.0;
    };
    const auto fTwentyPct = [](int k) -> double { return 0.2 * static_cast<double>(k); };
    const auto fSinJitter = [](int k) -> double { return static_cast<double>(k) + 0.06 * std::sin(0.5 * static_cast<double>(k)); };

    for (const int s : {1, -1}) {
        QTemporaryDir dHalfJump, dLastJump, dMidStall, dSinJitter, dSinAir;
        QTemporaryDir dMidRevDown, dMidRevUp, d20PctDown, d20PctUp;
        ASSERT_TRUE(dHalfJump.isValid() && dLastJump.isValid() && dMidStall.isValid() &&
                    dSinJitter.isValid() && dSinAir.isValid() &&
                    dMidRevDown.isValid() && dMidRevUp.isValid() &&
                    d20PctDown.isValid() && d20PctUp.isValid());
        const QString tag = (s > 0) ? QStringLiteral("p1") : QStringLiteral("m1");
        makeCustomDirFRun(dHalfJump.path(), QStringLiteral("hel_half_jmp_") + tag, QStringLiteral("Downward"), s, false,
                          [](int k) { return (k < 48) ? 0.0 : 95.0; });
        makeCustomDirFRun(dLastJump.path(), QStringLiteral("hel_last_jmp_") + tag, QStringLiteral("Downward"), s, false,
                          [](int k) { return (k < 95) ? 0.0 : 95.0; });
        makeCustomDirFRun(dMidStall.path(), QStringLiteral("hel_mid_stl_") + tag, QStringLiteral("Downward"), s, false,
                          [](int k) { return (k < 30) ? static_cast<double>(k) : ((k < 42) ? 30.0 : static_cast<double>(k - 12)); });
        makeCustomDirFRun(dSinJitter.path(), QStringLiteral("hel_sin_jit_") + tag, QStringLiteral("Downward"), s, false, fSinJitter);
        makeCustomDirFRun(dSinAir.path(), QStringLiteral("hel_sin_air_") + tag, QStringLiteral("Downward"), s, true, fSinJitter);

        makeCustomDirFRun(dMidRevDown.path(), QStringLiteral("hel_mrev_d_") + tag, QStringLiteral("Downward"), s, false, fMidReversal);
        makeCustomDirFRun(dMidRevUp.path(), QStringLiteral("hel_mrev_u_") + tag, QStringLiteral("Upward"), s, false, fMidReversal);
        makeCustomDirFRun(d20PctDown.path(), QStringLiteral("hel_20pct_d_") + tag, QStringLiteral("Downward"), s, false, fTwentyPct);
        makeCustomDirFRun(d20PctUp.path(), QStringLiteral("hel_20pct_u_") + tag, QStringLiteral("Upward"), s, false, fTwentyPct);

        verifyAllThreePaths(dHalfJump.path(), negRoi, false, 0.0, "#48->#49", (s > 0) ? "half_jump_s_pos" : "half_jump_s_neg");
        verifyAllThreePaths(dLastJump.path(), negRoi, false, 0.0, "#95->#96", (s > 0) ? "last_jump_s_pos" : "last_jump_s_neg");
        verifyAllThreePaths(dMidStall.path(), negRoi, false, 0.0, "prolonged Z stall", (s > 0) ? "mid_stall_s_pos" : "mid_stall_s_neg");
        verifyAllThreePaths(dMidRevDown.path(), negRoi, false, 0.0, "backtracking", (s > 0) ? "mid_rev_down_pos" : "mid_rev_down_neg");
        verifyAllThreePaths(dMidRevUp.path(), posRoi, false, 0.0, "backtracking", (s > 0) ? "mid_rev_up_pos" : "mid_rev_up_neg");
        verifyAllThreePaths(d20PctDown.path(), negRoi, false, 0.0, "PI-complete", (s > 0) ? "pct20_down_pos" : "pct20_down_neg");
        verifyAllThreePaths(d20PctUp.path(), posRoi, false, 0.0, "PI-complete", (s > 0) ? "pct20_up_pos" : "pct20_up_neg");
        verifyAllThreePaths(dSinJitter.path(), negRoi, true, 0.025, nullptr, (s > 0) ? "sin_jitter_s_pos" : "sin_jitter_s_neg");
        verifyAllThreePaths(dSinAir.path(), negRoi, true, 0.0, nullptr, (s > 0) ? "sin_air_s_pos" : "sin_air_s_neg");
    }
    // Legitimate partial-overlap ROI (Z=[-10, 0] partially intersects valid PI [-33.92, -5.67]) MUST still pass!
    verifyAllThreePaths(dNormJitter.path(), {-15.0, 15.0, -15.0, 15.0, -10.0, 0.0}, true, 0.0, nullptr, "partial_pi_overlap_valid");

    // PR #21 review 6537263653:
    // 1) Frozen angle (all theta=0) & mid-scan angle reversal (37.5 deg) -> MUST reject on all 3 paths
    //    (and verify background ring 13<=r<=14.5 mm mean |val| on normal CW/CCW controls!)
    // 2) Proportional angle+Z halving (1 turn completed when 2 turns planned, ROI=[-12,-6] inside measured PI) -> MUST reject
    // 3) ROI Z disjoint from measured PI-complete [-33.92,-5.67] (Z=[8,11] and Z=[-50,-47]) -> MUST reject (preview ok)
    auto makeAngleAndZRun = [&](const QString &dirPath, const QString &runId,
                                const QString &rotDirStr, double plannedSpanDeg,
                                const std::function<double(int)> &angOfK,
                                const std::function<double(int)> &fOfK) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), QStringLiteral("Downward"));
        helObj.insert(QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame"));
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), 1);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod; g.sddMm = sdd; g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = 31.5; g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, plannedSpanDeg);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), rotDirStr);
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        for (int k = 0; k < totalFrames; ++k) {
            const double ang = angOfK(k);
            const double fk = fOfK(k);
            const double sz = szOrigin - fk * dzStep;
            const double dz = dzOrigin - fk * dzStep;
            w.appendProjectionFloat32Raw(k + 1, cylViews[static_cast<std::size_t>(k)],
                                         detCols, detRows, ang, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    const auto angNormal = [&](int k) { return 7.5 * static_cast<double>(k); };
    const auto fNormal = [](int k) { return static_cast<double>(k); };
    const auto angMidRev = [](int k) -> double {
        double gVal = 0.0;
        if (k <= 39) gVal = static_cast<double>(k);
        else if (k <= 44) gVal = static_cast<double>(78 - k);
        else gVal = 34.0 + 61.0 * static_cast<double>(k - 44) / 51.0;
        return 7.5 * gVal;
    };

    QTemporaryDir dAngFrozen, dAngMidRev, dHalfScaleBoth, dNormCwRing, dNormCcwRing, dBadCcwPosSpan;
    ASSERT_TRUE(dAngFrozen.isValid() && dAngMidRev.isValid() && dHalfScaleBoth.isValid() &&
                dNormCwRing.isValid() && dNormCcwRing.isValid() && dBadCcwPosSpan.isValid());
    makeAngleAndZRun(dAngFrozen.path(), QStringLiteral("hel_ang_frozen"), QStringLiteral("CW"), 720.0,
                     [](int) { return 0.0; }, fNormal);
    makeAngleAndZRun(dAngMidRev.path(), QStringLiteral("hel_ang_mrev"), QStringLiteral("CW"), 720.0,
                     angMidRev, fNormal);
    makeAngleAndZRun(dHalfScaleBoth.path(), QStringLiteral("hel_half_both"), QStringLiteral("CW"), 720.0,
                     [](int k) { return 3.75 * static_cast<double>(k); },
                     [](int k) { return 0.5 * static_cast<double>(k); });
    makeAngleAndZRun(dNormCwRing.path(), QStringLiteral("hel_norm_cw"), QStringLiteral("CW"), 720.0,
                     angNormal, fNormal);
    makeAngleAndZRun(dNormCcwRing.path(), QStringLiteral("hel_norm_ccw"), QStringLiteral("CCW"), -720.0,
                     [](int k) { return -7.5 * static_cast<double>(k); }, fNormal);
    makeAngleAndZRun(dBadCcwPosSpan.path(), QStringLiteral("hel_bad_ccw_pos"), QStringLiteral("CCW"), 720.0,
                     angNormal, fNormal);

    // 1) Frozen angle, mid-scan angle reversal, and contradictory CCW/+720 span -> MUST reject across all 3 paths
    verifyAllThreePaths(dAngFrozen.path(), negRoi, false, 0.0, "repeated/stuck angle", "ang_frozen");
    verifyAllThreePaths(dAngMidRev.path(), negRoi, false, 0.0, "direction reversal at view #41", "ang_mid_reversal");
    verifyAllThreePaths(dBadCcwPosSpan.path(), negRoi, false, 0.0, "Contradictory rotationDir (CCW)", "ccw_contradictory_pos_span");
    // 2) Proportional angle+Z halving (1 turn vs 2 planned) -> MUST reject even when ROI=[-12,-6] lies inside measured PI
    verifyAllThreePaths(dHalfScaleBoth.path(), {-15.0, 15.0, -15.0, 15.0, -12.0, -6.0}, false, 0.0,
                        "mismatches planned span", "half_angle_and_z_1turn");
    // 3) ROI Z outside measured PI-complete [-33.92,-5.67] yet touching cone reach -> MUST reject (preview still ok)
    verifyAllThreePaths(dNormCwRing.path(), {-15.0, 15.0, -15.0, 15.0, 8.0, 11.0}, false, 0.0,
                        "PI-complete axial interval", "roi_disjoint_pi_high");
    verifyAllThreePaths(dNormCwRing.path(), {-15.0, 15.0, -15.0, 15.0, -50.0, -47.0}, false, 0.0,
                        "PI-complete axial interval", "roi_disjoint_pi_low");

    // Normal CW (+720) & CCW (-720) centered cylinder controls: verify center (~0.025) AND outer ring 13<=r<=14.5 mm (<0.005)!
    for (const auto &[dirPath, lbl] : std::vector<std::pair<QString, const char *>>{
             {dNormCwRing.path(), "norm_cw_ring"}, {dNormCcwRing.path(), "norm_ccw_ring"}}) {
        verifyAllThreePaths(dirPath, negRoi, true, 0.025, nullptr, lbl);
        QTemporaryDir outRing;
        ASSERT_TRUE(outRing.isValid());
        IncrementalSessionOptions opts;
        opts.hardwareProfile = HardwareProfile::CpuOnly;
        opts.exportOpts.outputDir = outRing.path();
        opts.exportOpts.filePrefix = QString::fromLatin1(lbl);
        auto src = std::make_shared<OfflineDatasetProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(dirPath, &err));
        HelicalIncrementalReconSession sess;
        ASSERT_TRUE(sess.open(src, negRoi, opts, &err));
        const auto fin = sess.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << lbl << ": " << fin.errorText.toStdString();
        std::vector<float> mid;
        ASSERT_TRUE(sess.copySliceFloat32(sess.volumeNz() / 2, &mid));
        const int nx = negRoi.nx(vox), ny = negRoi.ny(vox);
        double ringAbsSum = 0.0;
        int ringCnt = 0;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = negRoi.yMinMm + (static_cast<double>(iy) + 0.5) * vox;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = negRoi.xMinMm + (static_cast<double>(ix) + 0.5) * vox;
                const double r = std::hypot(x, y);
                if (r >= 13.0 && r <= 14.5) {
                    ringAbsSum += std::abs(static_cast<double>(mid[static_cast<std::size_t>(iy) * nx + ix]));
                    ++ringCnt;
                }
            }
        }
        ASSERT_GT(ringCnt, 50);
        EXPECT_LT(ringAbsSum / static_cast<double>(ringCnt), 0.005) << lbl;
    }

    // PR #21 review 6537530498:
    // 1) Independent eccentric cylinder at (5, 3) mm, R=4 mm, mu=0.025: CW (+7.5k) and CCW (-7.5k)
    //    MUST both localize centroid at (+5, +3) mm (zero coordinate flip!) across all 3 paths!
    auto makeEccentricRun = [&](const QString &dirPath, const QString &runId,
                                const QString &rotDirStr, double plannedSpanDeg,
                                double zShiftMm,
                                const std::function<double(int)> &angOfK,
                                const std::function<double(int)> &fOfK) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), QStringLiteral("Downward"));
        helObj.insert(QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame"));
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), 1);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod; g.sddMm = sdd; g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = 31.5; g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, plannedSpanDeg);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), rotDirStr);
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < totalFrames; ++k) {
            const double angDeg = angOfK(k);
            const double tRad = angDeg * 3.14159265358979323846 / 180.0;
            const double a = 5.0 * std::cos(tRad) + 3.0 * std::sin(tRad);
            const double b = 3.0 * std::cos(tRad) - 5.0 * std::sin(tRad);
            std::fill(frame.begin(), frame.end(), 0.0f);
            for (int r = 0; r < detRows; ++r) {
                const double v = (static_cast<double>(r) - 23.5) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double u = (static_cast<double>(c) - 31.5) * psize;
                    const double hyp = std::hypot(sdd, u);
                    const double d = ((sod - a) * u - sdd * b) / hyp;
                    if (std::abs(d) < 4.0) {
                        const double chord = 2.0 * std::sqrt(16.0 - d * d);
                        const double secCone = std::sqrt(1.0 + (v * v) / (sdd * sdd + u * u));
                        frame[static_cast<std::size_t>(r) * detCols + c] = static_cast<float>(0.025 * chord * secCone);
                    }
                }
            }
            const double fk = fOfK(k);
            const double sz = szOrigin + zShiftMm - fk * dzStep;
            const double dz = dzOrigin + zShiftMm - fk * dzStep;
            w.appendProjectionFloat32Raw(k + 1, frame, detCols, detRows, angDeg, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    QTemporaryDir dEccCw, dEccCcw, dShiftPlus32, dShiftMinus32, dShiftPlus20, dNonUnifSevere, dNonUnifMild;
    ASSERT_TRUE(dEccCw.isValid() && dEccCcw.isValid() && dShiftPlus32.isValid() &&
                dShiftMinus32.isValid() && dShiftPlus20.isValid() &&
                dNonUnifSevere.isValid() && dNonUnifMild.isValid());
    makeEccentricRun(dEccCw.path(), QStringLiteral("hel_ecc_cw"), QStringLiteral("CW"), 720.0, 0.0, angNormal, fNormal);
    makeEccentricRun(dEccCcw.path(), QStringLiteral("hel_ecc_ccw"), QStringLiteral("CCW"), -720.0, 0.0,
                     [](int k) { return -7.5 * static_cast<double>(k); }, fNormal);

    for (const auto &[dirPath, lbl] : std::vector<std::pair<QString, const char *>>{
             {dEccCw.path(), "ecc_cw_5_3"}, {dEccCcw.path(), "ecc_ccw_5_3"}}) {
        verifyAllThreePaths(dirPath, negRoi, true, 0.0, nullptr, lbl);
        QTemporaryDir outEcc;
        ASSERT_TRUE(outEcc.isValid());
        IncrementalSessionOptions opts;
        opts.hardwareProfile = HardwareProfile::CpuOnly;
        opts.exportOpts.outputDir = outEcc.path();
        opts.exportOpts.filePrefix = QString::fromLatin1(lbl);
        auto src = std::make_shared<OfflineDatasetProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(dirPath, &err));
        HelicalIncrementalReconSession sess;
        ASSERT_TRUE(sess.open(src, negRoi, opts, &err));
        const auto fin = sess.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << lbl << ": " << fin.errorText.toStdString();
        std::vector<float> mid;
        ASSERT_TRUE(sess.copySliceFloat32(sess.volumeNz() / 2, &mid));
        const int nx = negRoi.nx(vox), ny = negRoi.ny(vox);
        double wSum = 0.0, wxSum = 0.0, wySum = 0.0, coreSum = 0.0;
        int coreCnt = 0;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = negRoi.yMinMm + (static_cast<double>(iy) + 0.5) * vox;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = negRoi.xMinMm + (static_cast<double>(ix) + 0.5) * vox;
                const double val = static_cast<double>(mid[static_cast<std::size_t>(iy) * nx + ix]);
                if (val >= 0.0125) {
                    wSum += val; wxSum += val * x; wySum += val * y;
                }
                if (std::hypot(x - 5.0, y - 3.0) <= 2.5) {
                    coreSum += val; ++coreCnt;
                }
            }
        }
        ASSERT_GT(wSum, 0.1) << lbl;
        EXPECT_NEAR(wxSum / wSum, 5.0, 0.5) << lbl;
        EXPECT_NEAR(wySum / wSum, 3.0, 0.5) << lbl;
        EXPECT_NEAR(coreSum / static_cast<double>(std::max(1, coreCnt)), 0.025, 0.003) << lbl;
    }

    // 2) Measured Z baseline shifted by ±32 mm or +20 mm relative to planned szOriginMm -> MUST reject across all 3 paths!
    makeEccentricRun(dShiftPlus32.path(), QStringLiteral("hel_shift_p32"), QStringLiteral("CW"), 720.0, +32.0, angNormal, fNormal);
    makeEccentricRun(dShiftMinus32.path(), QStringLiteral("hel_shift_m32"), QStringLiteral("CW"), 720.0, -32.0, angNormal, fNormal);
    makeEccentricRun(dShiftPlus20.path(), QStringLiteral("hel_shift_p20"), QStringLiteral("CW"), 720.0, +20.0, angNormal, fNormal);
    verifyAllThreePaths(dShiftPlus32.path(), {-15.0, 15.0, -15.0, 15.0, 8.0, 18.0}, false, 0.0,
                        "deviates from planned Z baseline", "origin_shift_plus32");
    verifyAllThreePaths(dShiftMinus32.path(), {-15.0, 15.0, -15.0, 15.0, -56.0, -46.0}, false, 0.0,
                        "deviates from planned Z baseline", "origin_shift_minus32");
    verifyAllThreePaths(dShiftPlus20.path(), {-15.0, 15.0, -15.0, 15.0, -4.0, 6.0}, false, 0.0,
                        "deviates from planned Z baseline", "origin_shift_plus20");

    // 3) Non-uniform sampling (same total turns, same pitch, same endpoints): severe (0.5x/1.86x) and mild (1.2x/0.8x) -> MUST reject!
    const auto fNonUnifSevere = [](int k) -> double {
        return (k <= 60) ? (0.5 * static_cast<double>(k))
                         : (30.0 + 65.0 * static_cast<double>(k - 60) / 35.0);
    };
    const auto fNonUnifMild = [](int k) -> double {
        return (k <= 48) ? (1.2 * static_cast<double>(k))
                         : (57.6 + (95.0 - 57.6) * static_cast<double>(k - 48) / 47.0);
    };
    makeEccentricRun(dNonUnifSevere.path(), QStringLiteral("hel_nonunif_sev"), QStringLiteral("CW"), 720.0, 0.0,
                     [&](int k) { return 7.5 * fNonUnifSevere(k); }, fNonUnifSevere);
    makeEccentricRun(dNonUnifMild.path(), QStringLiteral("hel_nonunif_mld"), QStringLiteral("CW"), 720.0, 0.0,
                     [&](int k) { return 7.5 * fNonUnifMild(k); }, fNonUnifMild);
    verifyAllThreePaths(dNonUnifSevere.path(), negRoi, false, 0.0, "non-uniform", "nonunif_severe");
    verifyAllThreePaths(dNonUnifMild.path(), negRoi, false, 0.0, "non-uniform", "nonunif_mild");
}

TEST(CtReconStreaming, HelicalCcwGridRoundingCrossVersionResumeAndCbctSpanCompat) {
    const int projsPerTurn = 48;
    const int totalFrames = 96;
    const double pitchMm = 20.0;
    const double dzStep = pitchMm / static_cast<double>(projsPerTurn);
    const int detCols = 64, detRows = 48;
    const double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5;
    const double szOrigin = 50.0, dzOrigin = 65.0;
    constexpr double kPiL = 3.14159265358979323846;

    auto makeEccCcwDir = [&](const QString &dirPath, const QString &runId,
                             bool pendingAutoCor, double plantedCorResPx) {
        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitchMm);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), QStringLiteral("Downward"));
        helObj.insert(QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame"));
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), 1);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod; g.sddMm = sdd; g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = 31.5; g.vCenterPx = 23.5;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, -720.0,
                                                   false, 0, 0, 0.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), QStringLiteral("CCW"));
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        if (pendingAutoCor) {
            QJsonObject gm = sessObj.value(QStringLiteral("geometry")).toObject();
            QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
            dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
            gm.insert(QStringLiteral("detector"), dm);
            sessObj.insert(QStringLiteral("geometry"), gm);
        }
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < totalFrames; ++k) {
            const double angDeg = -7.5 * static_cast<double>(k);
            const double tRad = angDeg * kPiL / 180.0;
            const double a = 5.0 * std::cos(tRad) + 3.0 * std::sin(tRad);
            const double b = 3.0 * std::cos(tRad) - 5.0 * std::sin(tRad);
            std::fill(frame.begin(), frame.end(), 0.0f);
            for (int r = 0; r < detRows; ++r) {
                const double v = (static_cast<double>(r) - 23.5) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double u = (static_cast<double>(c) - (31.5 + plantedCorResPx)) * psize;
                    const double hyp = std::hypot(sdd, u);
                    const double d = ((sod - a) * u - sdd * b) / hyp;
                    if (std::abs(d) < 4.0) {
                        const double chord = 2.0 * std::sqrt(16.0 - d * d);
                        const double secCone = std::sqrt(1.0 + (v * v) / (sdd * sdd + u * u));
                        frame[static_cast<std::size_t>(r) * detCols + c] = static_cast<float>(0.025 * chord * secCone);
                    }
                }
            }
            const double sz = szOrigin - static_cast<double>(k) * dzStep;
            const double dz = dzOrigin - static_cast<double>(k) * dzStep;
            w.appendProjectionFloat32Raw(k + 1, frame, detCols, detRows, angDeg, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    auto measureCentroid = [&](const std::vector<float> &slice, const ReconRoiBox &roi,
                               double thresh, double *outCx, double *outCy) {
        const int nx = roi.nx(vox), ny = roi.ny(vox);
        double wSum = 0.0, wx = 0.0, wy = 0.0;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * vox;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * vox;
                const double val = static_cast<double>(slice[static_cast<std::size_t>(iy) * nx + ix]);
                if (val >= thresh) { wSum += val; wx += val * x; wy += val * y; }
            }
        }
        ASSERT_GT(wSum, 0.05);
        *outCx = wx / wSum;
        *outCy = wy / wSum;
    };

    auto maxAbsDiff = [](const std::vector<float> &a, const std::vector<float> &b) -> double {
        EXPECT_EQ(a.size(), b.size());
        double m = 0.0;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) {
            m = std::max(m, std::abs(static_cast<double>(a[i]) - static_cast<double>(b[i])));
        }
        return m;
    };

    QTemporaryDir ccwDir, ccwAutoCorDir;
    ASSERT_TRUE(ccwDir.isValid() && ccwAutoCorDir.isValid());
    makeEccCcwDir(ccwDir.path(), QStringLiteral("ccw_grid_01"), false, 0.0);
    makeEccCcwDir(ccwAutoCorDir.path(), QStringLiteral("ccw_autocor_01"), true, 1.0);

    // 1) Odd-row rounding, non-integer height, and asymmetric ROI CCW alignment (zero 1-row shift!)
    const ReconRoiBox roiSym{-15.0, 15.0, -15.0, 15.0, -24.0, -14.0};
    const ReconRoiBox roiOdd{-15.0, 15.0, -15.0, 14.5, -24.0, -14.0};     // height 29.5 -> 59 -> rounded even 60
    const ReconRoiBox roiNonInt{-15.0, 15.0, -15.0, 14.26, -24.0, -14.0}; // height 29.26 -> 59 -> rounded even 60
    const ReconRoiBox roiAsymOdd{-15.0, 15.0, -11.0, 18.5, -24.0, -14.0}; // anchored at -11 -> [-11, +19] (60 rows)
    const ReconRoiBox roiAsymRef{-15.0, 15.0, -11.0, 19.0, -24.0, -14.0}; // exact [-11, +19] (60 rows)

    auto runFreshMidSlice = [&](const QString &srcDir, const ReconRoiBox &roi, const QString &outPath,
                                const QString &prefix, std::vector<float> *outMid, IncrementalFinalizeResult *outFin = nullptr) {
        IncrementalSessionOptions opts;
        opts.hardwareProfile = HardwareProfile::CpuOnly;
        opts.exportOpts.outputDir = outPath;
        opts.exportOpts.filePrefix = prefix;
        opts.exportOpts.bitDepth = OutputBitDepth::UInt16;
        auto src = std::make_shared<OfflineDatasetProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(srcDir, &err)) << err.toStdString();
        HelicalIncrementalReconSession sess;
        ASSERT_TRUE(sess.open(src, roi, opts, &err)) << err.toStdString();
        const auto fin = sess.finalizeAndVerify();
        ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
        ASSERT_TRUE(sess.copySliceFloat32(sess.volumeNz() / 2, outMid));
        if (outFin) *outFin = fin;
    };

    QTemporaryDir outSym, outOdd, outNonInt, outAsymOdd, outAsymRef, outAutoCor;
    ASSERT_TRUE(outSym.isValid() && outOdd.isValid() && outNonInt.isValid() &&
                outAsymOdd.isValid() && outAsymRef.isValid() && outAutoCor.isValid());
    std::vector<float> midSym, midOdd, midNonInt, midAsymOdd, midAsymRef, midAutoCor;
    IncrementalFinalizeResult finSym;
    runFreshMidSlice(ccwDir.path(), roiSym, outSym.path(), QStringLiteral("sym"), &midSym, &finSym);
    runFreshMidSlice(ccwDir.path(), roiOdd, outOdd.path(), QStringLiteral("odd"), &midOdd);
    runFreshMidSlice(ccwDir.path(), roiNonInt, outNonInt.path(), QStringLiteral("nonint"), &midNonInt);
    runFreshMidSlice(ccwDir.path(), roiAsymOdd, outAsymOdd.path(), QStringLiteral("asymodd"), &midAsymOdd);
    runFreshMidSlice(ccwDir.path(), roiAsymRef, outAsymRef.path(), QStringLiteral("asymref"), &midAsymRef);
    runFreshMidSlice(ccwAutoCorDir.path(), roiOdd, outAutoCor.path(), QStringLiteral("autocor"), &midAutoCor);

    EXPECT_LT(maxAbsDiff(midSym, midOdd), 1e-6);
    EXPECT_LT(maxAbsDiff(midSym, midNonInt), 1e-6);
    EXPECT_LT(maxAbsDiff(midAsymOdd, midAsymRef), 1e-6);

    double cx = 0.0, cy = 0.0;
    measureCentroid(midSym, roiSym, 0.0125, &cx, &cy);
    EXPECT_NEAR(cx, 5.0, 0.5); EXPECT_NEAR(cy, 3.0, 0.5);
    measureCentroid(midAsymOdd, roiAsymOdd, 0.0125, &cx, &cy);
    EXPECT_NEAR(cx, 5.0, 0.5); EXPECT_NEAR(cy, 3.0, 0.5);
    measureCentroid(midAutoCor, roiOdd, 0.0125, &cx, &cy);
    EXPECT_NEAR(cx, 5.0, 0.5); EXPECT_NEAR(cy, 3.0, 0.5);

    // Direct read-back of exported slice_0010.tif must also confirm (+5, +3) centroid on disk!
    {
        helical::DatasetScanInfo single;
        single.valid = true;
        single.format = helical::ProjectionFormat::TiffUInt16;
        single.framePaths = {QDir(outSym.path()).filePath(QStringLiteral("sym_0010.tif"))};
        helical::HelicalGeometryParams hp;
        hp.detCols = roiSym.nx(vox); hp.detRows = roiSym.ny(vox); hp.verticalFlip = false;
        std::vector<float> diskPx;
        QString ioErr;
        ASSERT_TRUE(helical::loadProjectionFloat32(single, hp, 0, &diskPx, &ioErr)) << ioErr.toStdString();
        const float maxDisk = *std::max_element(diskPx.begin(), diskPx.end());
        ASSERT_GT(maxDisk, 1000.0f);
        measureCentroid(diskPx, roiSym, 0.5 * static_cast<double>(maxDisk), &cx, &cy);
        EXPECT_NEAR(cx, 5.0, 0.5); EXPECT_NEAR(cy, 3.0, 0.5);
    }

    // 2) Cross-version legacy (v2 / 4557fad1) checkpoint MUST be rejected with Conflict across:
    //    (a) partial completed, (b) all completed awaiting export, (c) mid-export paused with legacy TIFFs;
    //    while same-version (v3) resume across all 3 phases succeeds bit-identically!
    {
        auto srcHdr = std::make_shared<CommittedStreamProjectionSource>();
        QString err;
        ASSERT_TRUE(srcHdr->open(ccwDir.path(), &err));
        const ReconSessionHeader hdr = srcHdr->header();
        QString prefixSha;
        ASSERT_TRUE(computeConsumedProjectionPrefixSha256(srcHdr.get(), totalFrames, &prefixSha, &err));

        const int nx = roiSym.nx(vox), ny = roiSym.ny(vox), nz = roiSym.nz(vox);
        const std::vector<float> fakeLegacyFlippedSlab(static_cast<std::size_t>(nz) * ny * nx, 0.01f);

        auto testLegacyCkPhase = [&](SessionExecutionPhase phase, int completedSlabs, int exportedSlices, const char *label) {
            QTemporaryDir legOut;
            ASSERT_TRUE(legOut.isValid());
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = legOut.path();
            opts.exportOpts.filePrefix = QStringLiteral("leg");
            opts.exportOpts.bitDepth = OutputBitDepth::UInt16;
            const QString ckDir = resolveTaskCheckpointDir(opts, hdr.runId);

            SessionCheckpointData meta;
            meta.taskId = hdr.runId;
            meta.runId = hdr.runId;
            meta.geomCalibVersion = hdr.geomCalibVersion;
            meta.scanSessionSha256 = hdr.rawSessionSha256;
            meta.roiSignature = makeReconRoiSignature(roiSym, hdr.toBaseReconGeometry());
            // Simulate legacy v2 digest (distinct from current v3 algorithm/coord-mapping digest)
            meta.paramDigestSha256 = QString(64, QLatin1Char('a'));
            meta.state = SessionRunState::Paused;
            meta.parkedPhase = phase;
            meta.resumeGranularity = ResumeGranularity::InPlaceSlabBoundary;
            meta.processedUpToIndex = totalFrames;
            meta.completedSlabs = completedSlabs;
            meta.reusableOfficialSlabsCompleted = completedSlabs;
            meta.exportedSliceCount = exportedSlices;
            meta.consumedProjectionCount = totalFrames;
            meta.consumedPrefixSha256 = prefixSha;
            meta.activeUCorPx = 31.5;
            meta.layout.modality = ReconModality::Helical;
            meta.layout.nx = nx; meta.layout.ny = ny; meta.layout.totalNz = nz;
            meta.layout.plannedProjectionCount = totalFrames;
            meta.layout.slabs.push_back(CheckpointSlabLayoutEntry{0, 0, nz, true, completedSlabs > 0});
            if (completedSlabs > 0) meta.savedSlabIndices.push_back(0);

            std::vector<std::pair<int, const std::vector<float> *>> slabs;
            if (completedSlabs > 0) slabs.emplace_back(0, &fakeLegacyFlippedSlab);
            ASSERT_TRUE(saveSessionCheckpointAtomic(ckDir, meta, slabs, &err)) << label << ": " << err.toStdString();

            for (int iz = 0; iz < exportedSlices; ++iz) {
                QFile::copy(QDir(outSym.path()).filePath(QStringLiteral("sym_0000.tif")),
                            QDir(legOut.path()).filePath(QStringLiteral("leg_%1.tif").arg(iz, 4, 10, QLatin1Char('0'))));
            }

            auto srcNew = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(srcNew->open(ccwDir.path(), &err));
            HelicalIncrementalReconSession sess;
            QString openErr;
            EXPECT_FALSE(sess.open(srcNew, roiSym, opts, &openErr)) << label;
            EXPECT_EQ(sess.state(), SessionRunState::Conflict) << label;
            EXPECT_TRUE(openErr.contains(QStringLiteral("mismatch"), Qt::CaseInsensitive)) << label << ": " << openErr.toStdString();
            EXPECT_FALSE(QFileInfo::exists(QDir(legOut.path()).filePath(QStringLiteral("recon_metadata.json")))) << label;
        };

        testLegacyCkPhase(SessionExecutionPhase::HelicalSlab, 0, 0, "legacy_v2_partial");
        testLegacyCkPhase(SessionExecutionPhase::HelicalSlab, 1, 0, "legacy_v2_all_completed");
        testLegacyCkPhase(SessionExecutionPhase::FinalExport, 1, 10, "legacy_v2_mid_export");

        // Same-version (v3) pause/resume MUST succeed and match fresh CCW mid-slice bit-identically!
        QTemporaryDir sameVerOut;
        ASSERT_TRUE(sameVerOut.isValid());
        IncrementalSessionOptions svOpts;
        svOpts.hardwareProfile = HardwareProfile::CpuOnly;
        svOpts.exportOpts.outputDir = sameVerOut.path();
        svOpts.exportOpts.filePrefix = QStringLiteral("samever");
        svOpts.exportOpts.bitDepth = OutputBitDepth::UInt16;
        {
            auto s1Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s1Src->open(ccwDir.path(), &err));
            HelicalIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(s1Src, roiSym, svOpts, &err)) << err.toStdString();
            ASSERT_TRUE(s1.stepIncremental().ok);
            s1.requestPause(QStringLiteral("same-ver-pause"));
            ASSERT_TRUE(s1.stepIncremental().ok);
            EXPECT_EQ(s1.state(), SessionRunState::Paused);
        }
        {
            auto s2Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s2Src->open(ccwDir.path(), &err));
            HelicalIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(s2Src, roiSym, svOpts, &err)) << err.toStdString();
            const auto finSv = s2.finalizeAndVerify();
            ASSERT_TRUE(finSv.ok && finSv.publishable) << finSv.errorText.toStdString();
            std::vector<float> midSv;
            ASSERT_TRUE(s2.copySliceFloat32(s2.volumeNz() / 2, &midSv));
            EXPECT_LT(maxAbsDiff(midSv, midSym), 1e-6);
        }
    }

    // 3) Circular / TX CBCT Auto-COR compatibility with CW (+360) and CCW (-360) signed spans,
    //    plus explicit rejection of contradictory CCW/+360 and CW/-360 combinations!
    {
        ReconGeometry gCb;
        gCb.modality = ReconModality::ConeBeam;
        gCb.sodMm = 200.0; gCb.sddMm = 400.0;
        gCb.detCols = 64; gCb.detRows = 32;
        gCb.pixelWidthMm = 1.0; gCb.pixelHeightMm = 1.0;
        gCb.voxelWidthMm = 0.5; gCb.voxelHeightMm = 0.5;
        gCb.uCorPx = 31.5; gCb.vCenterPx = 15.5;
        gCb.totalFrames = 36; gCb.projsPerTurn = 36;
        const ReconRoiBox cbRoi{-12.0, 12.0, -12.0, 12.0, -2.0, 2.0};
        const int cnx = cbRoi.nx(gCb.voxelWidthMm), cny = cbRoi.ny(gCb.voxelWidthMm), cnz = cbRoi.nz(gCb.voxelHeightMm);
        const std::vector<float> cbPh = makeCylinderPinPhantom(cnx, cny, cnz, cbRoi.xMinMm, cbRoi.yMinMm, cbRoi.zMinMm,
                                                               gCb.voxelWidthMm, gCb.voxelHeightMm, 9.0, 3.5, -2.5);
        LeapReconBackend leap;

        auto runCbctAutoCorSpan = [&](const QString &rotStr, double spanDeg, bool decreasingAngles,
                                      bool expectPublishable, const char *label) {
            ReconGeometry gSim = gCb;
            gSim.rotationDir = (rotStr == QStringLiteral("CCW")) ? RotationDirection::CounterClockwise : RotationDirection::Clockwise;
            gSim.angularSpanDeg = std::abs(spanDeg);
            gSim.anglesDeg.resize(36);
            for (int i = 0; i < 36; ++i) gSim.anglesDeg[static_cast<std::size_t>(i)] = (decreasingAngles ? -10.0 : 10.0) * i;
            gSim.uCorPx = 31.5 + 1.0; // planted +1.0 px residual
            const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, cbRoi, cbPh, HardwareProfile::CpuOnly);
            ASSERT_TRUE(fp.ok) << label << ": " << fp.errorText.toStdString();

            QTemporaryDir rDir, oDir;
            ASSERT_TRUE(rDir.isValid() && oDir.isValid());
            SessionWriterHelper w{rDir.path()};
            QJsonObject sj = buildCbctSessionJson(QString::fromLatin1(label), gCb, 36, 36, spanDeg, false, 0, 0, 0.0);
            QJsonObject traj = sj.value(QStringLiteral("plannedTrajectory")).toObject();
            traj.insert(QStringLiteral("rotationDir"), rotStr);
            sj.insert(QStringLiteral("plannedTrajectory"), traj);
            QJsonObject gm = sj.value(QStringLiteral("geometry")).toObject();
            QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
            dm.insert(QStringLiteral("corInitMode"), QStringLiteral("PendingAuto"));
            gm.insert(QStringLiteral("detector"), dm);
            sj.insert(QStringLiteral("geometry"), gm);
            w.writeSessionJson(sj);
            const std::size_t fn = static_cast<std::size_t>(gCb.detRows) * gCb.detCols;
            for (int i = 0; i < 36; ++i) {
                std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * fn,
                                     fp.projections.begin() + static_cast<std::size_t>(i + 1) * fn);
                w.appendProjectionFloat32Raw(i + 1, f, gCb.detCols, gCb.detRows, gSim.anglesDeg[static_cast<std::size_t>(i)], 0.0, 0.0, 0.0);
            }
            w.writeFinalJson(QStringLiteral("Completed"), 36, true);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            QString err;
            ASSERT_TRUE(src->open(rDir.path(), &err)) << label << ": " << err.toStdString();
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = oDir.path();
            opts.exportOpts.filePrefix = QString::fromLatin1(label);
            LeapIncrementalReconSession sess;
            ASSERT_TRUE(sess.open(src, cbRoi, opts, &err)) << label << ": " << err.toStdString();
            const auto fin = sess.finalizeAndVerify();
            EXPECT_EQ(fin.publishable, expectPublishable) << label << " err=" << fin.errorText.toStdString();
            if (expectPublishable) {
                EXPECT_NEAR(fin.progress.corRecord.solvedCorResidualPx, 1.0, 0.45) << label;
            }
        };

        runCbctAutoCorSpan(QStringLiteral("CW"), +360.0, false, true, "cbct_autocor_cw_pos");
        runCbctAutoCorSpan(QStringLiteral("CCW"), -360.0, true, true, "cbct_autocor_ccw_neg");
        runCbctAutoCorSpan(QStringLiteral("CCW"), +360.0, false, false, "cbct_autocor_ccw_bad_pos");
        runCbctAutoCorSpan(QStringLiteral("CW"), -360.0, true, false, "cbct_autocor_cw_bad_neg");
    }
}

TEST(CtReconStreaming, CbctAndTxFinalPublishAngularValidationAcrossCorModesAndResume) {
    // PR #21 review 6538005082:
    // Verify final publish ALWAYS enforces complete measured angular sequence & coverage checks
    // regardless of COR mode (LockedManual, PendingAuto full-manifest, PendingAuto early-locked
    // before late bad frames arrive, pause/resume, and offline v1).
    ReconGeometry gBase;
    gBase.modality = ReconModality::ConeBeam;
    gBase.sodMm = 200.0; gBase.sddMm = 400.0;
    gBase.detCols = 80; gBase.detRows = 48;
    gBase.pixelWidthMm = 1.0; gBase.pixelHeightMm = 1.0;
    gBase.voxelWidthMm = 0.5; gBase.voxelHeightMm = 0.5;
    gBase.uCorPx = 39.5; gBase.vCenterPx = 23.5;
    gBase.totalFrames = 60; gBase.projsPerTurn = 60;
    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = roi.nx(gBase.voxelWidthMm), ny = roi.ny(gBase.voxelWidthMm), nz = roi.nz(gBase.voxelHeightMm);
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              gBase.voxelWidthMm, gBase.voxelHeightMm, 17.0, 6.0, -4.0);
    LeapReconBackend leap;
    const std::size_t frameN = static_cast<std::size_t>(gBase.detRows) * gBase.detCols;

    auto makeSessionObj = [&](const QString &runId, bool txEnabled, const QString &rotStr,
                              double spanDeg, bool pendingAuto, double manualResidualPx) {
        ReconGeometry g = gBase;
        if (txEnabled) {
            g.txOffset.enabled = true;
            g.txOffset.txCenterMm = 120.0;
            g.txOffset.txActualMm = 130.0;
            g.txOffset.txSignToDetectorU = 1;
            g.offsetScan = true;
        }
        QJsonObject sj = buildCbctSessionJson(runId, g, 60, 60, spanDeg, false, 0, 0,
                                              pendingAuto ? 0.0 : manualResidualPx);
        QJsonObject traj = sj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), rotStr);
        sj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject gm = sj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), pendingAuto ? QStringLiteral("PendingAuto") : QStringLiteral("LockedManual"));
        gm.insert(QStringLiteral("detector"), dm);
        sj.insert(QStringLiteral("geometry"), gm);
        sj.insert(QStringLiteral("validationPolicy"),
                  QJsonObject{{QStringLiteral("maxAllowedAngularGapDeg"), 18.0}});
        return sj;
    };

    auto forwardForAngles = [&](bool txEnabled, const QString &rotStr, double spanDeg,
                                const std::vector<double> &anglesDeg) {
        ReconGeometry gSim = gBase;
        gSim.rotationDir = (rotStr == QStringLiteral("CCW")) ? RotationDirection::CounterClockwise : RotationDirection::Clockwise;
        gSim.angularSpanDeg = std::abs(spanDeg);
        gSim.anglesDeg = anglesDeg;
        gSim.uCorPx = 39.5 + 1.0; // planted +1.0 px residual
        if (txEnabled) {
            gSim.txOffset.enabled = true;
            gSim.txOffset.txCenterMm = 120.0;
            gSim.txOffset.txActualMm = 130.0;
            gSim.txOffset.txSignToDetectorU = 1;
            gSim.offsetScan = true;
        }
        const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::CpuOnly);
        EXPECT_TRUE(fp.ok) << fp.errorText.toStdString();
        return fp.projections;
    };

    auto checkFinalArtifacts = [](const IncrementalFinalizeResult &fin, const QString &outDir,
                                  bool expectPublishable, const char *errSubstr, const char *tag) {
        EXPECT_EQ(fin.publishable, expectPublishable) << tag << " err=" << fin.errorText.toStdString();
        if (!expectPublishable) {
            EXPECT_EQ(fin.exportedSlices, 0) << tag;
            EXPECT_FALSE(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("recon_metadata.json")))) << tag;
            EXPECT_TRUE(QDir(outDir).entryList(QStringList{QStringLiteral("*.tif")}, QDir::Files).isEmpty()) << tag;
            if (errSubstr && errSubstr[0] != '\0') {
                const QString combined = fin.errorText + QLatin1Char(' ') + fin.progress.corRecord.note;
                EXPECT_TRUE(combined.contains(QString::fromLatin1(errSubstr), Qt::CaseInsensitive))
                    << tag << " diag=" << combined.toStdString();
            }
        } else {
            EXPECT_TRUE(fin.ok) << tag << " err=" << fin.errorText.toStdString();
            EXPECT_GT(fin.exportedSlices, 0) << tag;
            EXPECT_TRUE(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("recon_metadata.json")))) << tag;
        }
    };

    // --- Part 1: LockedManual & PendingAuto full-manifest across online, pause/resume, offline ---
    auto testCompleteDataset3Paths = [&](bool txEnabled, const QString &rotStr, double spanDeg,
                                         bool pendingAuto, const std::vector<double> &anglesDeg,
                                         bool expectPublishable, const char *errSubstr, const char *label) {
        const std::vector<float> projs = forwardForAngles(txEnabled, rotStr, spanDeg, anglesDeg);
        ASSERT_EQ(projs.size(), static_cast<std::size_t>(60) * frameN);

        QTemporaryDir rDir, outDirect, outResumed, outOffline;
        ASSERT_TRUE(rDir.isValid() && outDirect.isValid() && outResumed.isValid() && outOffline.isValid());
        SessionWriterHelper w{rDir.path()};
        w.writeSessionJson(makeSessionObj(QString::fromLatin1(label), txEnabled, rotStr, spanDeg, pendingAuto, 1.0));
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(projs.begin() + static_cast<std::size_t>(i) * frameN,
                                 projs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, gBase.detCols, gBase.detRows, anglesDeg[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txEnabled ? 130.0 : 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);

        QString err;
        // 1) Direct online
        {
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = outDirect.path();
            opts.exportOpts.filePrefix = QString::fromLatin1(label);
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(rDir.path(), &err));
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, roi, opts, &err));
            ASSERT_TRUE(s.stepIncremental().ok);
            checkFinalArtifacts(s.finalizeAndVerify(), outDirect.path(), expectPublishable, errSubstr, label);
        }
        // 2) Pause + reopen resume
        {
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.maxViewsPerIncrementalUnit = 30;
            opts.exportOpts.outputDir = outResumed.path();
            opts.exportOpts.filePrefix = QString::fromLatin1(label);
            auto s1Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s1Src->open(rDir.path(), &err));
            LeapIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(s1Src, roi, opts, &err));
            ASSERT_TRUE(s1.stepIncremental().ok);
            s1.requestPause(QStringLiteral("mid-pause"));
            ASSERT_TRUE(s1.stepIncremental().ok);

            auto s2Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s2Src->open(rDir.path(), &err));
            LeapIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(s2Src, roi, opts, &err));
            checkFinalArtifacts(s2.finalizeAndVerify(), outResumed.path(), expectPublishable, errSubstr, label);
        }
        // 3) Offline v1
        {
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = outOffline.path();
            opts.exportOpts.filePrefix = QString::fromLatin1(label);
            auto src = std::make_shared<OfflineDatasetProjectionSource>();
            ASSERT_TRUE(src->open(rDir.path(), &err));
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, roi, opts, &err));
            checkFinalArtifacts(s.finalizeAndVerify(), outOffline.path(), expectPublishable, errSubstr, label);
        }
    };

    std::vector<double> angUnder270(60), angGap30(60), angDup52(60), angCw360(60), angCcw360(60), angShort220(60);
    for (int i = 0; i < 60; ++i) {
        angUnder270[static_cast<std::size_t>(i)] = 4.5 * i;
        angGap30[static_cast<std::size_t>(i)] = (i < 30) ? (5.0 * i) : (195.0 + 5.5 * (i - 30));
        angDup52[static_cast<std::size_t>(i)] = 6.0 * i;
        angCw360[static_cast<std::size_t>(i)] = 6.0 * i;
        angCcw360[static_cast<std::size_t>(i)] = -6.0 * i;
        angShort220[static_cast<std::size_t>(i)] = (220.0 / 60.0) * i;
    }
    angDup52[51] = angDup52[50]; // view #52 repeats #51

    // Finding 1: TX LockedManual under-rotated 270 deg, interior gap #30->#31, duplicate #52, and contradictory CCW/+360
    testCompleteDataset3Paths(true, QStringLiteral("CW"), 360.0, false, angUnder270, false, "below required", "tx_manual_270");
    testCompleteDataset3Paths(true, QStringLiteral("CW"), 360.0, false, angGap30, false, "gap", "tx_manual_gap31");
    testCompleteDataset3Paths(true, QStringLiteral("CW"), 360.0, false, angDup52, false, "#52", "tx_manual_dup52");
    testCompleteDataset3Paths(true, QStringLiteral("CCW"), 360.0, false, angCw360, false, "Contradictory", "tx_manual_ccw_pos");

    // Valid controls: TX CW +360, TX CCW -360 (both LockedManual & PendingAuto), and legitimate Circular short-scan 220 deg!
    testCompleteDataset3Paths(true, QStringLiteral("CW"), 360.0, false, angCw360, true, nullptr, "tx_manual_cw_ok");
    testCompleteDataset3Paths(true, QStringLiteral("CCW"), -360.0, true, angCcw360, true, nullptr, "tx_auto_ccw_ok");
    testCompleteDataset3Paths(false, QStringLiteral("CW"), 220.0, false, angShort220, true, nullptr, "circ_short220_ok");

    // --- Part 2: PendingAuto locks early at frame 45, then late view #52 arrives duplicated or reversed ---
    auto testEarlyLockThenLateBadView = [&](bool txEnabled, double stepDeg, double badAngle52Deg,
                                            const char *errSubstr, const char *label) {
        std::vector<double> fullAngles(60);
        for (int i = 0; i < 60; ++i) fullAngles[static_cast<std::size_t>(i)] = stepDeg * i;
        fullAngles[51] = badAngle52Deg;
        const std::vector<float> projs = forwardForAngles(txEnabled, QStringLiteral("CW"), 360.0, fullAngles);
        ASSERT_EQ(projs.size(), static_cast<std::size_t>(60) * frameN);

        // Online continuous + paused-at-45-and-resumed + offline v1
        QTemporaryDir rDir, outCont, outResumed, outOffline;
        ASSERT_TRUE(rDir.isValid() && outCont.isValid() && outResumed.isValid() && outOffline.isValid());
        SessionWriterHelper w{rDir.path()};
        w.writeSessionJson(makeSessionObj(QString::fromLatin1(label), txEnabled, QStringLiteral("CW"), 360.0, true, 0.0));
        for (int i = 0; i < 45; ++i) {
            std::vector<float> f(projs.begin() + static_cast<std::size_t>(i) * frameN,
                                 projs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, gBase.detCols, gBase.detRows, fullAngles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txEnabled ? 130.0 : 120.0);
        }

        QString err;
        // Start continuous online session & paused-at-45 session BEFORE late views 46..60 arrive!
        IncrementalSessionOptions optsCont;
        optsCont.hardwareProfile = HardwareProfile::CpuOnly;
        optsCont.exportOpts.outputDir = outCont.path();
        optsCont.exportOpts.filePrefix = QString::fromLatin1(label);
        auto srcCont = std::make_shared<CommittedStreamProjectionSource>();
        ASSERT_TRUE(srcCont->open(rDir.path(), &err));
        LeapIncrementalReconSession sCont;
        ASSERT_TRUE(sCont.open(srcCont, roi, optsCont, &err));
        const auto st45 = sCont.stepIncremental();
        ASSERT_TRUE(st45.ok) << label;
        ASSERT_EQ(st45.progress.corRecord.status, CorSolveStatus::SolvedLocked) << label;

        IncrementalSessionOptions optsRes = optsCont;
        optsRes.exportOpts.outputDir = outResumed.path();
        {
            auto srcP = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(srcP->open(rDir.path(), &err));
            LeapIncrementalReconSession sP;
            ASSERT_TRUE(sP.open(srcP, roi, optsRes, &err));
            ASSERT_TRUE(sP.stepIncremental().ok);
            ASSERT_EQ(sP.progress().corRecord.status, CorSolveStatus::SolvedLocked) << label;
            sP.requestPause(QStringLiteral("pause-at-45"));
            ASSERT_TRUE(sP.stepIncremental().ok);
        }

        // Now append remaining views 46..60 (including bad view #52) and write final manifest
        for (int i = 45; i < 60; ++i) {
            std::vector<float> f(projs.begin() + static_cast<std::size_t>(i) * frameN,
                                 projs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, gBase.detCols, gBase.detRows, fullAngles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txEnabled ? 130.0 : 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);

        // 1) Continuous online session finishes & MUST reject at finalize!
        ASSERT_TRUE(sCont.stepIncremental().ok);
        checkFinalArtifacts(sCont.finalizeAndVerify(), outCont.path(), false, errSubstr, label);

        // 2) Resumed session from frame-45 checkpoint MUST reject at finalize!
        {
            auto srcR = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(srcR->open(rDir.path(), &err));
            LeapIncrementalReconSession sR;
            ASSERT_TRUE(sR.open(srcR, roi, optsRes, &err));
            checkFinalArtifacts(sR.finalizeAndVerify(), outResumed.path(), false, errSubstr, label);
        }

        // 3) Offline v1 reopen MUST reject identically!
        {
            IncrementalSessionOptions optsOff = optsCont;
            optsOff.exportOpts.outputDir = outOffline.path();
            auto srcO = std::make_shared<OfflineDatasetProjectionSource>();
            ASSERT_TRUE(srcO->open(rDir.path(), &err));
            LeapIncrementalReconSession sO;
            ASSERT_TRUE(sO.open(srcO, roi, optsOff, &err));
            checkFinalArtifacts(sO.finalizeAndVerify(), outOffline.path(), false, errSubstr, label);
        }
    };

    // Circular early-locked at 45 (270 deg) -> late view #52 duplicate (300 deg) or reversed (299 deg)
    testEarlyLockThenLateBadView(false, 6.0, 300.0, "#52", "circ_earlylock_dup52");
    testEarlyLockThenLateBadView(false, 6.0, 299.0, "#52", "circ_earlylock_rev52");
    // TX early-locked at 45 (8*45=360 deg) -> late view #52 duplicate (400 deg)
    testEarlyLockThenLateBadView(true, 8.0, 400.0, "#52", "tx_earlylock_dup52");
}

TEST(CtReconStreaming, CbctStartTurnAlignmentSpanMismatchSingleFrameAndClosedSeamResume) {
    // PR #21 review 6538227899:
    // 1) Full-turn equivalent start angle (+360/-360) aligns Parker weights cleanly (zero all-black TIFFs),
    //    while real +90 deg start-angle drift is rejected;
    // 2) Planned-vs-measured span mismatch (720->360, 360->480, 330->210, TX 720->360) rejected while
    //    legitimate 210/220 short-scans and 720 multi-turn controls pass quantitatively;
    // 3) Single-projection (plannedProjectionCount=1) CT v1 sessions rejected on both online & offline;
    // 4) Closed-360 seam (60 frames, 360k/59) preserved bit-identically across pause@30 & pause@45 resume!
    ReconGeometry gBase;
    gBase.modality = ReconModality::ConeBeam;
    gBase.sodMm = 200.0; gBase.sddMm = 400.0;
    gBase.detCols = 80; gBase.detRows = 48;
    gBase.pixelWidthMm = 1.0; gBase.pixelHeightMm = 1.0;
    gBase.voxelWidthMm = 0.5; gBase.voxelHeightMm = 0.5;
    gBase.uCorPx = 39.5; gBase.vCenterPx = 23.5;
    gBase.totalFrames = 60; gBase.projsPerTurn = 60;
    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = roi.nx(gBase.voxelWidthMm), ny = roi.ny(gBase.voxelWidthMm), nz = roi.nz(gBase.voxelHeightMm);
    const std::size_t frameN = static_cast<std::size_t>(gBase.detRows) * gBase.detCols;
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              gBase.voxelWidthMm, gBase.voxelHeightMm, 12.0, 5.0, -3.0);
    LeapReconBackend leap;

    auto makeSession = [&](const QString &runDir, const QString &runId, bool txOn,
                           const QString &rotStr, int nFrames, int projsPerTurn,
                           double plannedStartDeg, double plannedSpanDeg,
                           const std::vector<double> &anglesDeg) {
        ReconGeometry g = gBase;
        g.totalFrames = nFrames; g.projsPerTurn = projsPerTurn;
        g.startAngleDeg = plannedStartDeg;
        if (txOn) {
            g.txOffset.enabled = true; g.txOffset.txCenterMm = 120.0; g.txOffset.txActualMm = 130.0;
            g.txOffset.txSignToDetectorU = 1; g.offsetScan = true;
        }
        ReconGeometry gSim = g;
        gSim.rotationDir = (rotStr == QStringLiteral("CCW")) ? RotationDirection::CounterClockwise : RotationDirection::Clockwise;
        gSim.angularSpanDeg = std::abs(plannedSpanDeg);
        gSim.anglesDeg = anglesDeg;
        gSim.uCorPx = 40.5; // +1.0 px residual
        std::vector<float> projs;
        if (nFrames >= 2) {
            const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::CpuOnly);
            ASSERT_TRUE(fp.ok) << runId.toStdString() << ": " << fp.errorText.toStdString();
            projs = fp.projections;
        } else {
            projs.assign(frameN, 0.25f);
        }

        SessionWriterHelper w{runDir};
        QJsonObject sj = buildCbctSessionJson(runId, g, nFrames, projsPerTurn, plannedSpanDeg, false, 0, 0, 1.0);
        QJsonObject traj = sj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), rotStr);
        traj.insert(QStringLiteral("plannedStartAngleDeg"), plannedStartDeg);
        sj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject gm = sj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("LockedManual"));
        gm.insert(QStringLiteral("detector"), dm);
        sj.insert(QStringLiteral("geometry"), gm);
        sj.insert(QStringLiteral("validationPolicy"),
                  QJsonObject{{QStringLiteral("maxAllowedAngularGapDeg"), 18.0}});
        w.writeSessionJson(sj);
        for (int i = 0; i < nFrames; ++i) {
            std::vector<float> f(projs.begin() + static_cast<std::size_t>(i) * frameN,
                                 projs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, anglesDeg[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txOn ? 130.0 : 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), nFrames, true);
    };

    auto centerMean = [&](const std::vector<float> &vol) {
        const std::size_t midOff = static_cast<std::size_t>(nz / 2) * ny * nx;
        double sum = 0.0; int cnt = 0;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = roi.yMinMm + (static_cast<double>(iy) + 0.5) * gBase.voxelWidthMm;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = roi.xMinMm + (static_cast<double>(ix) + 0.5) * gBase.voxelWidthMm;
                if (std::hypot(x, y) <= 2.5) {
                    sum += static_cast<double>(vol[midOff + static_cast<std::size_t>(iy) * nx + ix]);
                    ++cnt;
                }
            }
        }
        return (cnt > 0) ? (sum / static_cast<double>(cnt)) : 0.0;
    };

    auto runOffline = [&](const QString &srcDir, const QString &outDir, const char *label,
                          bool expectPub, const char *errSubstr, std::vector<float> *outVol = nullptr) {
        IncrementalSessionOptions opts;
        opts.hardwareProfile = HardwareProfile::CpuOnly;
        opts.exportOpts.outputDir = outDir;
        opts.exportOpts.filePrefix = QString::fromLatin1(label);
        auto src = std::make_shared<OfflineDatasetProjectionSource>();
        QString err;
        ASSERT_TRUE(src->open(srcDir, &err)) << label << ": " << err.toStdString();
        LeapIncrementalReconSession s;
        ASSERT_TRUE(s.open(src, roi, opts, &err)) << label << ": " << err.toStdString();
        const auto fin = s.finalizeAndVerify();
        EXPECT_EQ(fin.publishable, expectPub) << label << " err=" << fin.errorText.toStdString();
        if (!expectPub) {
            EXPECT_EQ(fin.exportedSlices, 0) << label;
            EXPECT_FALSE(QFileInfo::exists(QDir(outDir).filePath(QStringLiteral("recon_metadata.json")))) << label;
            if (errSubstr) {
                EXPECT_TRUE(fin.errorText.contains(QString::fromLatin1(errSubstr), Qt::CaseInsensitive))
                    << label << " err=" << fin.errorText.toStdString();
            }
        } else {
            EXPECT_TRUE(fin.ok) << label;
            if (outVol) *outVol = extractFullVolume(s);
        }
    };

    // --- 1) Full-turn equivalent start angle (+360/-360) vs real +90 deg start drift ---
    {
        std::vector<double> cw0(60), cw360(60), ccw0(60), ccwM360(60), cwDrift90(60);
        for (int i = 0; i < 60; ++i) {
            const double d = 220.0 * static_cast<double>(i) / 60.0;
            cw0[static_cast<std::size_t>(i)] = d;
            cw360[static_cast<std::size_t>(i)] = 360.0 + d;
            ccw0[static_cast<std::size_t>(i)] = -d;
            ccwM360[static_cast<std::size_t>(i)] = -360.0 - d;
            cwDrift90[static_cast<std::size_t>(i)] = 90.0 + d;
        }
        QTemporaryDir dCw0, dCw360, dCcw0, dCcwM360, dDrift90;
        QTemporaryDir oCw0, oCw360, oCcw0, oCcwM360, oDrift90;
        ASSERT_TRUE(dCw0.isValid() && dCw360.isValid() && dCcw0.isValid() && dCcwM360.isValid() && dDrift90.isValid());
        ASSERT_TRUE(oCw0.isValid() && oCw360.isValid() && oCcw0.isValid() && oCcwM360.isValid() && oDrift90.isValid());
        makeSession(dCw0.path(), QStringLiteral("s_cw0"), false, QStringLiteral("CW"), 60, 60, 0.0, +220.0, cw0);
        makeSession(dCw360.path(), QStringLiteral("s_cw360"), false, QStringLiteral("CW"), 60, 60, 0.0, +220.0, cw360);
        makeSession(dCcw0.path(), QStringLiteral("s_ccw0"), false, QStringLiteral("CCW"), 60, 60, 0.0, -220.0, ccw0);
        makeSession(dCcwM360.path(), QStringLiteral("s_ccwm360"), false, QStringLiteral("CCW"), 60, 60, 0.0, -220.0, ccwM360);
        makeSession(dDrift90.path(), QStringLiteral("s_drift90"), false, QStringLiteral("CW"), 60, 60, 0.0, +220.0, cwDrift90);

        std::vector<float> vCw0, vCw360, vCcw0, vCcwM360;
        runOffline(dCw0.path(), oCw0.path(), "cw0", true, nullptr, &vCw0);
        runOffline(dCw360.path(), oCw360.path(), "cw360", true, nullptr, &vCw360);
        runOffline(dCcw0.path(), oCcw0.path(), "ccw0", true, nullptr, &vCcw0);
        runOffline(dCcwM360.path(), oCcwM360.path(), "ccwm360", true, nullptr, &vCcwM360);
        runOffline(dDrift90.path(), oDrift90.path(), "drift90", false, "deviates from plannedStartAngleDeg");

        EXPECT_NEAR(centerMean(vCw0), 0.020, 0.003);
        EXPECT_NEAR(centerMean(vCw360), centerMean(vCw0), 1e-4);
        EXPECT_NEAR(centerMean(vCcw0), 0.020, 0.003);
        EXPECT_NEAR(centerMean(vCcwM360), centerMean(vCcw0), 1e-4);
    }

    // --- 2) Planned-vs-measured span mismatch rejected; matched controls pass ---
    {
        std::vector<double> a6(60), a8(60), a12(60), a210(60);
        for (int i = 0; i < 60; ++i) {
            a6[static_cast<std::size_t>(i)] = 6.0 * i;
            a8[static_cast<std::size_t>(i)] = 8.0 * i;
            a12[static_cast<std::size_t>(i)] = 12.0 * i;
            a210[static_cast<std::size_t>(i)] = 210.0 * static_cast<double>(i) / 60.0;
        }
        QTemporaryDir d720u, d720ok, d360o, d330u, d210ok, dTx720u;
        QTemporaryDir o720u, o720ok, o360o, o330u, o210ok, oTx720u;
        ASSERT_TRUE(d720u.isValid() && d720ok.isValid() && d360o.isValid() && d330u.isValid() && d210ok.isValid() && dTx720u.isValid());
        ASSERT_TRUE(o720u.isValid() && o720ok.isValid() && o360o.isValid() && o330u.isValid() && o210ok.isValid() && oTx720u.isValid());
        makeSession(d720u.path(), QStringLiteral("c_720_360"), false, QStringLiteral("CW"), 60, 30, 0.0, 720.0, a6);
        makeSession(d720ok.path(), QStringLiteral("c_720_ok"), false, QStringLiteral("CW"), 60, 30, 0.0, 720.0, a12);
        makeSession(d360o.path(), QStringLiteral("c_360_480"), false, QStringLiteral("CW"), 60, 60, 0.0, 360.0, a8);
        makeSession(d330u.path(), QStringLiteral("c_330_210"), false, QStringLiteral("CW"), 60, 60, 0.0, 330.0, a210);
        makeSession(d210ok.path(), QStringLiteral("c_210_ok"), false, QStringLiteral("CW"), 60, 60, 0.0, 210.0, a210);
        makeSession(dTx720u.path(), QStringLiteral("tx_720_360"), true, QStringLiteral("CW"), 60, 30, 0.0, 720.0, a6);

        std::vector<float> v720ok, v210ok;
        runOffline(d720u.path(), o720u.path(), "c_720_360", false, "mismatches plannedAngularSpanDeg");
        runOffline(d360o.path(), o360o.path(), "c_360_480", false, "mismatches plannedAngularSpanDeg");
        runOffline(d330u.path(), o330u.path(), "c_330_210", false, "mismatches plannedAngularSpanDeg");
        runOffline(dTx720u.path(), oTx720u.path(), "tx_720_360", false, "mismatches plannedAngularSpanDeg");
        runOffline(d720ok.path(), o720ok.path(), "c_720_ok", true, nullptr, &v720ok);
        runOffline(d210ok.path(), o210ok.path(), "c_210_ok", true, nullptr, &v210ok);
        EXPECT_NEAR(centerMean(v720ok), 0.020, 0.003);
        EXPECT_NEAR(centerMean(v210ok), 0.020, 0.003);
    }

    // --- 3) Single-projection (plannedProjectionCount=1) CT v1 rejected on online & offline ---
    for (const bool txOn : {false, true}) {
        QTemporaryDir dSingle;
        ASSERT_TRUE(dSingle.isValid());
        makeSession(dSingle.path(), txOn ? QStringLiteral("single_tx") : QStringLiteral("single_circ"),
                    txOn, QStringLiteral("CW"), 1, 1, 0.0, 360.0, {0.0});
        QString err;
        CommittedStreamProjectionSource onSrc;
        EXPECT_FALSE(onSrc.open(dSingle.path(), &err)) << "tx=" << txOn;
        EXPECT_TRUE(err.contains(QStringLiteral("plannedProjectionCount"))) << err.toStdString();
        OfflineDatasetProjectionSource offSrc;
        EXPECT_FALSE(offSrc.open(dSingle.path(), &err)) << "tx=" << txOn;
    }

    // --- 4) Closed-360 seam (60 frames, projsPerTurn=60, theta=360k/59) bit-identical across pause@30 & pause@45 ---
    {
        std::vector<double> aClosed(60);
        for (int i = 0; i < 60; ++i) aClosed[static_cast<std::size_t>(i)] = 360.0 * static_cast<double>(i) / 59.0;
        for (const bool txOn : {false, true}) {
            QTemporaryDir dClosed, oFresh, oPause30, oPause45;
            ASSERT_TRUE(dClosed.isValid() && oFresh.isValid() && oPause30.isValid() && oPause45.isValid());
            makeSession(dClosed.path(), txOn ? QStringLiteral("cl360_tx") : QStringLiteral("cl360_circ"),
                        txOn, QStringLiteral("CW"), 60, 60, 0.0, 360.0, aClosed);
            std::vector<float> vFresh;
            runOffline(dClosed.path(), oFresh.path(), txOn ? "cl_tx_fresh" : "cl_c_fresh", true, nullptr, &vFresh);

            for (const auto &[pauseFrame, outDir] : std::vector<std::pair<int, QString>>{
                     {30, oPause30.path()}, {45, oPause45.path()}}) {
                QString err;
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.maxViewsPerIncrementalUnit = pauseFrame;
                opts.exportOpts.outputDir = outDir;
                opts.exportOpts.filePrefix = QStringLiteral("cl_res");
                {
                    auto s1Src = std::make_shared<CommittedStreamProjectionSource>();
                    ASSERT_TRUE(s1Src->open(dClosed.path(), &err));
                    LeapIncrementalReconSession s1;
                    ASSERT_TRUE(s1.open(s1Src, roi, opts, &err));
                    ASSERT_TRUE(s1.stepIncremental().ok);
                    s1.requestPause(QStringLiteral("closed-seam-pause"));
                    ASSERT_TRUE(s1.stepIncremental().ok);
                    EXPECT_EQ(s1.state(), SessionRunState::Paused);
                }
                {
                    auto s2Src = std::make_shared<CommittedStreamProjectionSource>();
                    ASSERT_TRUE(s2Src->open(dClosed.path(), &err));
                    LeapIncrementalReconSession s2;
                    ASSERT_TRUE(s2.open(s2Src, roi, opts, &err));
                    const auto fin = s2.finalizeAndVerify();
                    ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                    const std::vector<float> vRes = extractFullVolume(s2);
                    ASSERT_EQ(vRes.size(), vFresh.size());
                    double maxD = 0.0;
                    for (std::size_t idx = 0; idx < vFresh.size(); ++idx) {
                        maxD = std::max(maxD, std::abs(static_cast<double>(vRes[idx]) - static_cast<double>(vFresh[idx])));
                    }
                    EXPECT_LT(maxD, 1e-6) << "tx=" << txOn << " pauseAt=" << pauseFrame;
                }
            }
        }
    }
}

TEST(CtReconStreaming, CbctV4CheckpointZeroSpanAndRobustSeamClassification) {
    // PR #21 review 6538677281:
    // 1) Legacy (pre-v4) short-scan checkpoints (partial@45, all-accumulated@60, mid-export@6/12)
    //    MUST return Conflict (never reuse all-black/partial legacy slabs or TIFFs), while same-version
    //    v4 resume & clean recompute match bit-identically and produce non-zero TIFFs;
    // 2) plannedAngularSpanDeg = 0 / near-zero / non-numeric MUST be rejected at entry & finalize;
    // 3) Tiny 0.0001 deg jitter on view #2 (6.0504 -> 6.0505) MUST NOT flip open/closed-360 seam
    //    classification for either open (6k) or closed (360k/59) scans across Circular and TX!
    ReconGeometry gBase;
    gBase.modality = ReconModality::ConeBeam;
    gBase.sodMm = 200.0; gBase.sddMm = 400.0;
    gBase.detCols = 80; gBase.detRows = 48;
    gBase.pixelWidthMm = 1.0; gBase.pixelHeightMm = 1.0;
    gBase.voxelWidthMm = 0.5; gBase.voxelHeightMm = 0.5;
    gBase.uCorPx = 39.5; gBase.vCenterPx = 23.5;
    gBase.totalFrames = 60; gBase.projsPerTurn = 60;
    const ReconRoiBox roi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = roi.nx(gBase.voxelWidthMm), ny = roi.ny(gBase.voxelWidthMm), nz = roi.nz(gBase.voxelHeightMm);
    const std::size_t frameN = static_cast<std::size_t>(gBase.detRows) * gBase.detCols;
    const std::vector<float> phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                              gBase.voxelWidthMm, gBase.voxelHeightMm, 12.0, 5.0, -3.0);
    LeapReconBackend leap;

    auto writeRun = [&](const QString &dir, const QString &runId, bool txOn,
                        const QString &rotStr, int projsPerTurn, double spanDeg,
                        const std::vector<double> &anglesDeg, const std::vector<float> &projs,
                        bool nullSpan = false) {
        ReconGeometry g = gBase;
        g.projsPerTurn = projsPerTurn;
        if (txOn) {
            g.txOffset.enabled = true; g.txOffset.txCenterMm = 120.0; g.txOffset.txActualMm = 130.0;
            g.txOffset.txSignToDetectorU = 1; g.offsetScan = true;
        }
        SessionWriterHelper w{dir};
        QJsonObject sj = buildCbctSessionJson(runId, g, 60, projsPerTurn, spanDeg, false, 0, 0, 1.0);
        QJsonObject traj = sj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("rotationDir"), rotStr);
        if (nullSpan) traj.insert(QStringLiteral("plannedAngularSpanDeg"), QJsonValue::Null);
        sj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject gm = sj.value(QStringLiteral("geometry")).toObject();
        QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
        dm.insert(QStringLiteral("corInitMode"), QStringLiteral("LockedManual"));
        gm.insert(QStringLiteral("detector"), dm);
        sj.insert(QStringLiteral("geometry"), gm);
        sj.insert(QStringLiteral("validationPolicy"), QJsonObject{{QStringLiteral("maxAllowedAngularGapDeg"), 18.0}});
        w.writeSessionJson(sj);
        for (int i = 0; i < 60; ++i) {
            std::vector<float> f(projs.begin() + static_cast<std::size_t>(i) * frameN,
                                 projs.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, g.detCols, g.detRows, anglesDeg[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txOn ? 130.0 : 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 60, true);
    };

    // --- 1) Legacy (pre-v4) short-scan (+360 shift) checkpoint rejection across 3 phases + v4 resume ---
    {
        std::vector<double> ang360(60);
        for (int i = 0; i < 60; ++i) ang360[static_cast<std::size_t>(i)] = 360.0 + 220.0 * static_cast<double>(i) / 60.0;
        ReconGeometry gSim = gBase;
        gSim.projsPerTurn = 98; gSim.angularSpanDeg = 220.0; gSim.anglesDeg = ang360; gSim.uCorPx = 40.5;
        const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok);

        QTemporaryDir runDir, freshOut;
        ASSERT_TRUE(runDir.isValid() && freshOut.isValid());
        writeRun(runDir.path(), QStringLiteral("short_v4_01"), false, QStringLiteral("CW"), 98, 220.0, ang360, fp.projections);

        // Fresh v4 recompute reference
        std::vector<float> vFresh;
        {
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = freshOut.path();
            opts.exportOpts.filePrefix = QStringLiteral("fresh");
            auto src = std::make_shared<OfflineDatasetProjectionSource>();
            QString err;
            ASSERT_TRUE(src->open(runDir.path(), &err));
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, roi, opts, &err));
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            vFresh = extractFullVolume(s);
            const float peak = *std::max_element(vFresh.begin(), vFresh.end());
            EXPECT_GT(peak, 0.03f);
        }

        auto srcHdr = std::make_shared<CommittedStreamProjectionSource>();
        QString err;
        ASSERT_TRUE(srcHdr->open(runDir.path(), &err));
        const ReconSessionHeader hdr = srcHdr->header();
        const std::vector<float> zeroLegacySlab(static_cast<std::size_t>(nz) * ny * nx, 0.0f);

        auto checkLegacyPhaseRejected = [&](SessionExecutionPhase phase, int processed, int exported, const char *label) {
            QTemporaryDir legOut;
            ASSERT_TRUE(legOut.isValid());
            IncrementalSessionOptions opts;
            opts.hardwareProfile = HardwareProfile::CpuOnly;
            opts.exportOpts.outputDir = legOut.path();
            opts.exportOpts.filePrefix = QStringLiteral("leg");
            const QString ckDir = resolveTaskCheckpointDir(opts, hdr.runId);

            QString prefSha;
            ASSERT_TRUE(computeConsumedProjectionPrefixSha256(srcHdr.get(), processed, &prefSha, &err));
            SessionCheckpointData meta;
            meta.taskId = hdr.runId; meta.runId = hdr.runId;
            meta.geomCalibVersion = hdr.geomCalibVersion;
            meta.scanSessionSha256 = hdr.rawSessionSha256;
            meta.roiSignature = makeReconRoiSignature(roi, hdr.toBaseReconGeometry());
            // Legacy v3 digest (before v4 cbct-weighting tag)
            meta.paramDigestSha256 = QString(64, QLatin1Char('b'));
            meta.state = SessionRunState::Paused;
            meta.parkedPhase = phase;
            meta.resumeGranularity = ResumeGranularity::InPlaceViewBatch;
            meta.processedUpToIndex = processed;
            meta.reusableOfficialViewsCommitted = processed;
            meta.exportedSliceCount = exported;
            meta.consumedProjectionCount = processed;
            meta.consumedPrefixSha256 = prefSha;
            meta.activeUCorPx = 40.5;
            meta.layout.modality = ReconModality::ConeBeam;
            meta.layout.nx = nx; meta.layout.ny = ny; meta.layout.totalNz = nz;
            meta.layout.plannedProjectionCount = 60;
            meta.layout.slabs.push_back(CheckpointSlabLayoutEntry{0, 0, nz, true, phase == SessionExecutionPhase::FinalExport});
            meta.savedSlabIndices.push_back(0);

            std::vector<std::pair<int, const std::vector<float> *>> slabs{{0, &zeroLegacySlab}};
            ASSERT_TRUE(saveSessionCheckpointAtomic(ckDir, meta, slabs, &err)) << label;

            auto srcNew = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(srcNew->open(runDir.path(), &err));
            LeapIncrementalReconSession sNew;
            QString openErr;
            EXPECT_FALSE(sNew.open(srcNew, roi, opts, &openErr)) << label;
            EXPECT_EQ(sNew.state(), SessionRunState::Conflict) << label;
            EXPECT_FALSE(QFileInfo::exists(QDir(legOut.path()).filePath(QStringLiteral("recon_metadata.json")))) << label;
        };

        checkLegacyPhaseRejected(SessionExecutionPhase::IncrementalBatch, 44, 0, "legacy_v3_partial_44");
        checkLegacyPhaseRejected(SessionExecutionPhase::IncrementalBatch, 60, 0, "legacy_v3_accum_60");
        checkLegacyPhaseRejected(SessionExecutionPhase::FinalExport, 60, 6, "legacy_v3_mid_export");

        // Same-version v4 pause@45 -> resume MUST match fresh volume bit-identically!
        QTemporaryDir svOut;
        ASSERT_TRUE(svOut.isValid());
        IncrementalSessionOptions svOpts;
        svOpts.hardwareProfile = HardwareProfile::CpuOnly;
        svOpts.maxViewsPerIncrementalUnit = 45;
        svOpts.exportOpts.outputDir = svOut.path();
        svOpts.exportOpts.filePrefix = QStringLiteral("v4res");
        {
            auto s1Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s1Src->open(runDir.path(), &err));
            LeapIncrementalReconSession s1;
            ASSERT_TRUE(s1.open(s1Src, roi, svOpts, &err));
            ASSERT_TRUE(s1.stepIncremental().ok);
            s1.requestPause(QStringLiteral("v4-pause"));
            ASSERT_TRUE(s1.stepIncremental().ok);
            EXPECT_EQ(s1.state(), SessionRunState::Paused);
        }
        {
            auto s2Src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(s2Src->open(runDir.path(), &err));
            LeapIncrementalReconSession s2;
            ASSERT_TRUE(s2.open(s2Src, roi, svOpts, &err));
            const auto fin = s2.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            const std::vector<float> vRes = extractFullVolume(s2);
            double maxD = 0.0;
            for (std::size_t i = 0; i < vFresh.size(); ++i) {
                maxD = std::max(maxD, std::abs(static_cast<double>(vRes[i]) - static_cast<double>(vFresh[i])));
            }
            EXPECT_LT(maxD, 1e-6);
        }
    }

    // --- 2) plannedAngularSpanDeg = 0 / near-zero / null MUST be rejected at entry (online & offline) ---
    {
        std::vector<double> a6(60);
        for (int i = 0; i < 60; ++i) a6[static_cast<std::size_t>(i)] = 6.0 * i;
        const std::vector<float> dummyProjs(static_cast<std::size_t>(60) * frameN, 0.1f);
        for (const bool txOn : {false, true}) {
            QTemporaryDir dZero, dNearZero, dNull;
            ASSERT_TRUE(dZero.isValid() && dNearZero.isValid() && dNull.isValid());
            writeRun(dZero.path(), QStringLiteral("span_zero"), txOn, QStringLiteral("CW"), 60, 0.0, a6, dummyProjs);
            writeRun(dNearZero.path(), QStringLiteral("span_tiny"), txOn, QStringLiteral("CW"), 60, 0.0005, a6, dummyProjs);
            writeRun(dNull.path(), QStringLiteral("span_null"), txOn, QStringLiteral("CW"), 60, 360.0, a6, dummyProjs, true);
            for (const QString &p : {dZero.path(), dNearZero.path(), dNull.path()}) {
                QString err;
                CommittedStreamProjectionSource onSrc;
                EXPECT_FALSE(onSrc.open(p, &err)) << p.toStdString();
                EXPECT_TRUE(err.contains(QStringLiteral("plannedAngularSpanDeg"))) << err.toStdString();
                OfflineDatasetProjectionSource offSrc;
                EXPECT_FALSE(offSrc.open(p, &err)) << p.toStdString();
            }
        }
    }

    // --- 3) Tiny 0.0001 deg jitter on view #2 (6.0504 vs 6.0505) MUST NOT jump weights on open or closed 360 ---
    for (const bool txOn : {false, true}) {
        for (const bool closedRef : {false, true}) {
            std::vector<double> aLo(60), aHi(60);
            for (int i = 0; i < 60; ++i) {
                const double base = closedRef ? (360.0 * static_cast<double>(i) / 59.0) : (6.0 * static_cast<double>(i));
                aLo[static_cast<std::size_t>(i)] = base;
                aHi[static_cast<std::size_t>(i)] = base;
            }
            aLo[1] = 6.0504;
            aHi[1] = 6.0505;

            ReconGeometry gSim = gBase;
            gSim.angularSpanDeg = 360.0; gSim.anglesDeg = aLo; gSim.uCorPx = 40.5;
            if (txOn) {
                gSim.txOffset.enabled = true; gSim.txOffset.txCenterMm = 120.0; gSim.txOffset.txActualMm = 130.0;
                gSim.txOffset.txSignToDetectorU = 1; gSim.offsetScan = true;
            }
            const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::CpuOnly);
            ASSERT_TRUE(fp.ok);

            QTemporaryDir dLo, dHi, oLo, oHi;
            ASSERT_TRUE(dLo.isValid() && dHi.isValid() && oLo.isValid() && oHi.isValid());
            writeRun(dLo.path(), QStringLiteral("seam_lo"), txOn, QStringLiteral("CW"), 60, 360.0, aLo, fp.projections);
            writeRun(dHi.path(), QStringLiteral("seam_hi"), txOn, QStringLiteral("CW"), 60, 360.0, aHi, fp.projections);

            auto reconVol = [&](const QString &dir, const QString &out) {
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = out;
                opts.exportOpts.filePrefix = QStringLiteral("s");
                auto src = std::make_shared<OfflineDatasetProjectionSource>();
                QString err;
                EXPECT_TRUE(src->open(dir, &err)) << err.toStdString();
                LeapIncrementalReconSession s;
                EXPECT_TRUE(s.open(src, roi, opts, &err)) << err.toStdString();
                const auto fin = s.finalizeAndVerify();
                EXPECT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                return extractFullVolume(s);
            };

            const std::vector<float> vLo = reconVol(dLo.path(), oLo.path());
            const std::vector<float> vHi = reconVol(dHi.path(), oHi.path());
            ASSERT_EQ(vLo.size(), vHi.size());
            double maxD = 0.0;
            for (std::size_t i = 0; i < vLo.size(); ++i) {
                maxD = std::max(maxD, std::abs(static_cast<double>(vLo[i]) - static_cast<double>(vHi[i])));
            }
            EXPECT_LT(maxD, 1e-5) << "tx=" << txOn << " closed=" << closedRef << " maxD=" << maxD;
        }
    }

    // --- 4) PR #21 review 6539145409: Same-input invariance across ALL 4 incremental schedules ---
    // Open-360 (6k, view#2=6.0505 triggers false-closed on frame 2) and Closed-360 (360k/59, view#2=6.0504
    // triggers false-open on frame 2): per-frame stepIncremental, pause@2->reopen, step@2+step@45,
    // and full-manifest finalize MUST ALL match fresh offline float32 volume AND disk UInt16 TIFFs!
    for (const bool txOn : {false, true}) {
        for (const bool closedRef : {false, true}) {
            std::vector<double> ang(60);
            for (int i = 0; i < 60; ++i) {
                ang[static_cast<std::size_t>(i)] =
                    closedRef ? (360.0 * static_cast<double>(i) / 59.0) : (6.0 * static_cast<double>(i));
            }
            ang[1] = closedRef ? 6.0504 : 6.0505; // Deliberately misleads 2-frame provisional guess!

            ReconGeometry gSim = gBase;
            gSim.angularSpanDeg = 360.0; gSim.anglesDeg = ang; gSim.uCorPx = 40.5;
            if (txOn) {
                gSim.txOffset.enabled = true; gSim.txOffset.txCenterMm = 120.0; gSim.txOffset.txActualMm = 130.0;
                gSim.txOffset.txSignToDetectorU = 1; gSim.offsetScan = true;
            }
            const ForwardProjectResult fp = leap.forwardProjectVolume(gSim, roi, phantom, HardwareProfile::CpuOnly);
            ASSERT_TRUE(fp.ok);

            auto writePrefixFrames = [&](SessionWriterHelper &w, int fromIdx0, int toIdx0Excl) {
                for (int i = fromIdx0; i < toIdx0Excl; ++i) {
                    std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                         fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
                    w.appendProjectionFloat32Raw(i + 1, f, gBase.detCols, gBase.detRows,
                                                 ang[static_cast<std::size_t>(i)], 0.0, 0.0, txOn ? 130.0 : 120.0);
                }
            };
            auto initSessionDir = [&](const QString &dirPath, const QString &runId) {
                ReconGeometry g = gBase;
                if (txOn) {
                    g.txOffset.enabled = true; g.txOffset.txCenterMm = 120.0; g.txOffset.txActualMm = 130.0;
                    g.txOffset.txSignToDetectorU = 1; g.offsetScan = true;
                }
                SessionWriterHelper w{dirPath};
                QJsonObject sj = buildCbctSessionJson(runId, g, 60, 60, 360.0, false, 0, 0, 1.0);
                QJsonObject gm = sj.value(QStringLiteral("geometry")).toObject();
                QJsonObject dm = gm.value(QStringLiteral("detector")).toObject();
                dm.insert(QStringLiteral("corInitMode"), QStringLiteral("LockedManual"));
                gm.insert(QStringLiteral("detector"), dm);
                sj.insert(QStringLiteral("geometry"), gm);
                sj.insert(QStringLiteral("validationPolicy"), QJsonObject{{QStringLiteral("maxAllowedAngularGapDeg"), 18.0}});
                w.writeSessionJson(sj);
                return w;
            };

            // Ground-truth fresh offline reference on identical input
            QTemporaryDir refRun, refOut;
            ASSERT_TRUE(refRun.isValid() && refOut.isValid());
            {
                auto w = initSessionDir(refRun.path(), QStringLiteral("sched_ref"));
                writePrefixFrames(w, 0, 60);
                w.writeFinalJson(QStringLiteral("Completed"), 60, true);
            }
            std::vector<float> refVol;
            {
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = refOut.path();
                opts.exportOpts.filePrefix = QStringLiteral("s");
                auto src = std::make_shared<OfflineDatasetProjectionSource>();
                QString err;
                ASSERT_TRUE(src->open(refRun.path(), &err));
                LeapIncrementalReconSession s;
                ASSERT_TRUE(s.open(src, roi, opts, &err));
                const auto fin = s.finalizeAndVerify();
                ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                refVol = extractFullVolume(s);
            }

            auto compareVolAndTiffs = [&](const std::vector<float> &vol, const QString &outDir, const char *schedName) {
                ASSERT_EQ(vol.size(), refVol.size()) << schedName;
                double maxF = 0.0;
                for (std::size_t i = 0; i < refVol.size(); ++i) {
                    maxF = std::max(maxF, std::abs(static_cast<double>(vol[i]) - static_cast<double>(refVol[i])));
                }
                EXPECT_LT(maxF, 1e-6) << schedName << " tx=" << txOn << " closed=" << closedRef;
                helical::HelicalGeometryParams hp;
                hp.detCols = nx; hp.detRows = ny; hp.verticalFlip = false;
                for (int iz = 0; iz < nz; ++iz) {
                    helical::DatasetScanInfo siA, siB;
                    siA.valid = siB.valid = true;
                    siA.format = siB.format = helical::ProjectionFormat::TiffUInt16;
                    const QString fname = QStringLiteral("s_%1.tif").arg(iz, 4, 10, QLatin1Char('0'));
                    siA.framePaths = {QDir(refOut.path()).filePath(fname)};
                    siB.framePaths = {QDir(outDir).filePath(fname)};
                    std::vector<float> pA, pB;
                    QString ioErr;
                    ASSERT_TRUE(helical::loadProjectionFloat32(siA, hp, 0, &pA, &ioErr));
                    ASSERT_TRUE(helical::loadProjectionFloat32(siB, hp, 0, &pB, &ioErr));
                    ASSERT_EQ(pA.size(), pB.size());
                    float maxG = 0.0f;
                    for (std::size_t i = 0; i < pA.size(); ++i) maxG = std::max(maxG, std::abs(pA[i] - pB[i]));
                    EXPECT_LE(maxG, 1.0f) << schedName << " slice=" << iz;
                }
            };

            // Schedule A: Per-frame stepIncremental() for every frame 1..60
            {
                QTemporaryDir runDir, outDir;
                ASSERT_TRUE(runDir.isValid() && outDir.isValid());
                auto w = initSessionDir(runDir.path(), QStringLiteral("sched_perframe"));
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = outDir.path();
                opts.exportOpts.filePrefix = QStringLiteral("s");
                auto src = std::make_shared<CommittedStreamProjectionSource>();
                QString err;
                ASSERT_TRUE(src->open(runDir.path(), &err));
                LeapIncrementalReconSession s;
                ASSERT_TRUE(s.open(src, roi, opts, &err));
                for (int i = 0; i < 60; ++i) {
                    writePrefixFrames(w, i, i + 1);
                    ASSERT_TRUE(s.stepIncremental().ok);
                }
                w.writeFinalJson(QStringLiteral("Completed"), 60, true);
                const auto fin = s.finalizeAndVerify();
                ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                EXPECT_TRUE(fin.triggeredBackfillOrRecompute);
                compareVolAndTiffs(extractFullVolume(s), outDir.path(), "per_frame");
            }

            // Schedule B: Step at frame #2 -> pause -> reopen at frame #60 -> finalize
            {
                QTemporaryDir runDir, outDir;
                ASSERT_TRUE(runDir.isValid() && outDir.isValid());
                auto w = initSessionDir(runDir.path(), QStringLiteral("sched_pause2"));
                writePrefixFrames(w, 0, 2);
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = outDir.path();
                opts.exportOpts.filePrefix = QStringLiteral("s");
                QString err;
                {
                    auto src1 = std::make_shared<CommittedStreamProjectionSource>();
                    ASSERT_TRUE(src1->open(runDir.path(), &err));
                    LeapIncrementalReconSession s1;
                    ASSERT_TRUE(s1.open(src1, roi, opts, &err));
                    ASSERT_TRUE(s1.stepIncremental().ok);
                    EXPECT_EQ(s1.progress().processedUpToIndex, 1);
                    s1.requestPause(QStringLiteral("pause-at-2"));
                    ASSERT_TRUE(s1.stepIncremental().ok);
                    EXPECT_EQ(s1.state(), SessionRunState::Paused);
                }
                writePrefixFrames(w, 2, 60);
                w.writeFinalJson(QStringLiteral("Completed"), 60, true);
                {
                    auto src2 = std::make_shared<CommittedStreamProjectionSource>();
                    ASSERT_TRUE(src2->open(runDir.path(), &err));
                    LeapIncrementalReconSession s2;
                    ASSERT_TRUE(s2.open(src2, roi, opts, &err));
                    const auto fin = s2.finalizeAndVerify();
                    ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                    EXPECT_TRUE(fin.triggeredBackfillOrRecompute);
                    compareVolAndTiffs(extractFullVolume(s2), outDir.path(), "pause_at_2");
                }
            }

            // Schedule C: Step at frame #2 + step at frame #45 -> finalize at frame #60
            {
                QTemporaryDir runDir, outDir;
                ASSERT_TRUE(runDir.isValid() && outDir.isValid());
                auto w = initSessionDir(runDir.path(), QStringLiteral("sched_2_45"));
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = outDir.path();
                opts.exportOpts.filePrefix = QStringLiteral("s");
                auto src = std::make_shared<CommittedStreamProjectionSource>();
                QString err;
                ASSERT_TRUE(src->open(runDir.path(), &err));
                LeapIncrementalReconSession s;
                ASSERT_TRUE(s.open(src, roi, opts, &err));
                writePrefixFrames(w, 0, 2);
                ASSERT_TRUE(s.stepIncremental().ok);
                writePrefixFrames(w, 2, 45);
                ASSERT_TRUE(s.stepIncremental().ok);
                writePrefixFrames(w, 45, 60);
                w.writeFinalJson(QStringLiteral("Completed"), 60, true);
                const auto fin = s.finalizeAndVerify();
                ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                EXPECT_TRUE(fin.triggeredBackfillOrRecompute);
                compareVolAndTiffs(extractFullVolume(s), outDir.path(), "step_2_and_45");
            }

            // Schedule D: Direct full-manifest online finalize
            {
                QTemporaryDir outDir;
                ASSERT_TRUE(outDir.isValid());
                IncrementalSessionOptions opts;
                opts.hardwareProfile = HardwareProfile::CpuOnly;
                opts.exportOpts.outputDir = outDir.path();
                opts.exportOpts.filePrefix = QStringLiteral("s");
                auto src = std::make_shared<CommittedStreamProjectionSource>();
                QString err;
                ASSERT_TRUE(src->open(refRun.path(), &err));
                LeapIncrementalReconSession s;
                ASSERT_TRUE(s.open(src, roi, opts, &err));
                const auto fin = s.finalizeAndVerify();
                ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
                compareVolAndTiffs(extractFullVolume(s), outDir.path(), "full_manifest");
            }
        }
    }
}

TEST(CtReconStreaming, StrictPrincipalPointPresenceAndAcquisitionGeometryDirectAllModes) {
    // -------------------------------------------------------------------------
    // Part A: Review Item 3 — missing principal point arrays MUST NOT silently become (0, 0).
    //         Strict RequireExplicit rejects missing/malformed PP, accepts explicit [0, 0].
    //         AllowRawSizeMidpointFallback derives exact ((W-1)/2, (H-1)/2) through mapRawToOutput.
    // -------------------------------------------------------------------------
    auto makeMinimalSession = [](const QString &dir, int rawW, int rawH, QJsonArray roiArr,
                                 const QString &corInitMode, bool includeRawPp, bool includeOutPp,
                                 QJsonValue rawPpVal = QJsonValue(), QJsonValue outPpVal = QJsonValue(),
                                 bool txEnabled = false, double corResPx = 0.0,
                                 int cwDeg = 0, bool flipX = false, bool flipY = false,
                                 int binX = 1, int binY = 1, double basePix = 1.0) {
        QJsonObject det;
        det.insert(QStringLiteral("model"), QStringLiteral("Varex-4343HE"));
        det.insert(QStringLiteral("modeId"), QStringLiteral("M_TEST"));
        det.insert(QStringLiteral("binX"), binX);
        det.insert(QStringLiteral("binY"), binY);
        det.insert(QStringLiteral("rawWidth"), rawW);
        det.insert(QStringLiteral("rawHeight"), rawH);
        det.insert(QStringLiteral("basePixelWidthMm"), basePix);
        det.insert(QStringLiteral("basePixelHeightMm"), basePix);
        det.insert(QStringLiteral("pixelWidthMm"), basePix * binX);
        det.insert(QStringLiteral("pixelHeightMm"), basePix * binY);
        det.insert(QStringLiteral("clockwiseDegrees"), cwDeg);
        det.insert(QStringLiteral("flipX"), flipX);
        det.insert(QStringLiteral("flipY"), flipY);
        det.insert(QStringLiteral("roi"), roiArr);
        if (includeRawPp) det.insert(QStringLiteral("opticalPrincipalPointRawPx"), rawPpVal);
        if (includeOutPp) det.insert(QStringLiteral("principalPointOutputPx"), outPpVal);
        det.insert(QStringLiteral("corInitMode"), corInitMode);
        det.insert(QStringLiteral("corResidualPx"), corResPx);

        QJsonObject geomObj{
            {QStringLiteral("geomCalibVersion"), QStringLiteral("cal-direct-v1")},
            {QStringLiteral("sodMm"), 200.0},
            {QStringLiteral("sddMm"), 400.0},
            {QStringLiteral("detector"), det}};
        if (txEnabled) {
            geomObj.insert(QStringLiteral("tx"),
                           QJsonObject{{QStringLiteral("txCenterMm"), 120.0},
                                       {QStringLiteral("txActualMm"), 130.0},
                                       {QStringLiteral("txSignToDetectorU"), 1},
                                       {QStringLiteral("txSignAppliedInOutputCoords"), false},
                                       {QStringLiteral("txPoseSource"), QStringLiteral("Measured")},
                                       {QStringLiteral("txPoseTrusted"), true}});
        }

        QJsonObject root{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), QStringLiteral("pp_check")},
            {QStringLiteral("scanKind"), txEnabled ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT")},
            {QStringLiteral("plannedTrajectory"),
             QJsonObject{{QStringLiteral("plannedProjectionCount"), 36},
                         {QStringLiteral("projsPerTurn"), 36},
                         {QStringLiteral("plannedStartAngleDeg"), 0.0},
                         {QStringLiteral("plannedAngularSpanDeg"), 360.0},
                         {QStringLiteral("rotationDir"), QStringLiteral("CW")}}},
            {QStringLiteral("geometry"), geomObj},
            {QStringLiteral("intensity"),
             QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                         {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                         {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                         {QStringLiteral("appliedCorrections"),
                          QJsonObject{{QStringLiteral("offsetApplied"), true},
                                      {QStringLiteral("gainApplied"), true},
                                      {QStringLiteral("defectMapApplied"), true}}}}}};
        SessionWriterHelper w{dir};
        w.writeSessionJson(root);
        return w;
    };

    // A1: 80x48 ROI=[0,0,80,48] & 80x64 ROI=[0,16,80,48] with both PP arrays deleted
    for (const bool tx : {false, true}) {
        for (const QString &modeStr : {QStringLiteral("LockedManual"), QStringLiteral("PendingAuto")}) {
            QTemporaryDir d1, d2;
            ASSERT_TRUE(d1.isValid() && d2.isValid());
            makeMinimalSession(d1.path(), 80, 48, QJsonArray{0, 0, 80, 48}, modeStr, false, false, {}, {}, tx);
            makeMinimalSession(d2.path(), 80, 64, QJsonArray{0, 16, 80, 48}, modeStr, false, false, {}, {}, tx);

            CommittedStreamProjectionSource strictSrc;
            QString err;
            EXPECT_FALSE(strictSrc.open(d1.path(), &err));
            EXPECT_FALSE(err.isEmpty());
            err.clear();
            EXPECT_FALSE(strictSrc.open(d2.path(), &err));
            EXPECT_FALSE(err.isEmpty());

            CommittedStreamProjectionSource directSrc(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
            ASSERT_TRUE(directSrc.open(d1.path(), &err)) << err.toStdString();
            EXPECT_TRUE(directSrc.header().detector.principalPointDerivedFromRawSize);
            EXPECT_NEAR(directSrc.header().detector.principalPointOutputX, 39.5, 1e-6);
            EXPECT_NEAR(directSrc.header().detector.principalPointOutputY, 23.5, 1e-6);

            ASSERT_TRUE(directSrc.open(d2.path(), &err)) << err.toStdString();
            EXPECT_TRUE(directSrc.header().detector.principalPointDerivedFromRawSize);
            EXPECT_NEAR(directSrc.header().detector.principalPointOutputX, 39.5, 1e-6);
            EXPECT_NEAR(directSrc.header().detector.principalPointOutputY, 15.5, 1e-6);
        }
    }

    // A2: Explicit legitimate [0, 0] principal point is accepted; malformed/conflicting PP rejected in BOTH modes
    {
        QTemporaryDir dZero, dBadFmt, dConflict;
        ASSERT_TRUE(dZero.isValid() && dBadFmt.isValid() && dConflict.isValid());
        makeMinimalSession(dZero.path(), 80, 48, QJsonArray{0, 0, 80, 48}, QStringLiteral("LockedManual"),
                           true, true, QJsonArray{0.0, 0.0}, QJsonArray{0.0, 0.0});
        makeMinimalSession(dBadFmt.path(), 80, 48, QJsonArray{0, 0, 80, 48}, QStringLiteral("LockedManual"),
                           true, true, QJsonArray{QStringLiteral("0"), 0.0}, QJsonArray{0.0, 0.0});
        makeMinimalSession(dConflict.path(), 80, 64, QJsonArray{0, 16, 80, 48}, QStringLiteral("LockedManual"),
                           false, true, {}, QJsonArray{39.5, 20.0}); // disagrees with derived (39.5, 15.5)

        CommittedStreamProjectionSource strictSrc;
        QString err;
        ASSERT_TRUE(strictSrc.open(dZero.path(), &err)) << err.toStdString();
        EXPECT_NEAR(strictSrc.header().detector.principalPointOutputX, 0.0, 1e-6);
        EXPECT_NEAR(strictSrc.header().detector.principalPointOutputY, 0.0, 1e-6);
        EXPECT_FALSE(strictSrc.header().detector.principalPointDerivedFromRawSize);

        EXPECT_FALSE(strictSrc.open(dBadFmt.path(), &err));
        CommittedStreamProjectionSource directSrc(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
        EXPECT_FALSE(directSrc.open(dBadFmt.path(), &err));
        EXPECT_FALSE(directSrc.open(dConflict.path(), &err));
    }

    // -------------------------------------------------------------------------
    // Part B: Acquisition geometry coordinate matrix — 3032x3032 ROI=[100,299,2700,2120],
    //         odd/even sizes, rot 0/90/180/270, flipX/flipY, bin 2x2 (no double-bin!), calibrated raw PP priority
    // -------------------------------------------------------------------------
    {
        // Exact field example: 3032x3032, ROI=[100, 299, 2700, 2120], rot=0, no flip -> (1415.5, 1216.5)
        DetectorModeDescriptor d;
        d.rawWidth = 3032; d.rawHeight = 3032;
        d.roiX = 100; d.roiY = 299; d.roiW = 2700; d.roiH = 2120;
        d.pixelWidthMm = 0.139; d.pixelHeightMm = 0.139;
        QString err;
        ASSERT_TRUE(d.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, &err))
            << err.toStdString();
        EXPECT_TRUE(d.principalPointDerivedFromRawSize);
        EXPECT_NEAR(d.principalPointOutputX, 1415.5, 1e-6);
        EXPECT_NEAR(d.principalPointOutputY, 1216.5, 1e-6);

        // Bin 2x2: rawWidth/rawHeight already reflect current binned readout (1516x1516), NO double-bin!
        DetectorModeDescriptor dBin;
        dBin.rawWidth = 1516; dBin.rawHeight = 1516;
        dBin.binX = 2; dBin.binY = 2;
        dBin.basePixelWidthMm = 0.139; dBin.basePixelHeightMm = 0.139;
        dBin.pixelWidthMm = 0.278; dBin.pixelHeightMm = 0.278;
        dBin.roiX = 50; dBin.roiY = 150; dBin.roiW = 1350; dBin.roiH = 1060;
        ASSERT_TRUE(dBin.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, &err))
            << err.toStdString();
        EXPECT_NEAR(dBin.principalPointOutputX, 707.5, 1e-6);
        EXPECT_NEAR(dBin.principalPointOutputY, 607.5, 1e-6);

        // Odd size + rot 90 + flipX + flipY: raw 101x81 -> mid=(50.0, 40.0)
        // rot90: u=80-40=40, v=50, rotW=80, rotH=100; flipX: u=80-40=40; flipY: v=100-50=50; minus ROI[5,12] -> (35.0, 38.0)
        DetectorModeDescriptor dOdd;
        dOdd.rawWidth = 101; dOdd.rawHeight = 81;
        dOdd.clockwiseDegrees = 90; dOdd.flipX = true; dOdd.flipY = true;
        dOdd.roiX = 5; dOdd.roiY = 12; dOdd.roiW = 70; dOdd.roiH = 80;
        dOdd.pixelWidthMm = 0.2; dOdd.pixelHeightMm = 0.2;
        ASSERT_TRUE(dOdd.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, &err))
            << err.toStdString();
        EXPECT_NEAR(dOdd.principalPointOutputX, 35.0, 1e-6);
        EXPECT_NEAR(dOdd.principalPointOutputY, 38.0, 1e-6);

        // Calibrated raw PP takes priority over raw midpoint!
        DetectorModeDescriptor dCal = dOdd;
        dCal.hasOpticalPrincipalPointRaw = true;
        dCal.hasPrincipalPointOutput = false;
        dCal.opticalPrincipalPointRawX = 52.0;
        dCal.opticalPrincipalPointRawY = 39.0;
        // rot90: u=80-39=41, v=52; flipX: u=80-41=39; flipY: v=100-52=48; minus ROI[5,12] -> (34.0, 36.0)
        ASSERT_TRUE(dCal.resolveAndValidatePrincipalPoint(PrincipalPointResolutionMode::AllowRawSizeMidpointFallback, &err))
            << err.toStdString();
        EXPECT_FALSE(dCal.principalPointDerivedFromRawSize);
        EXPECT_NEAR(dCal.principalPointOutputX, 34.0, 1e-6);
        EXPECT_NEAR(dCal.principalPointOutputY, 36.0, 1e-6);
    }

    // -------------------------------------------------------------------------
    // Part C: End-to-End Online vs Offline + Pause/Resume + Zero Search Count
    //         for Circular CBCT (with asymmetric ROI, flipY, non-zero residual),
    //         TX-offset CBCT (tau=+10 mm, residual=0 geometric assumption),
    //         and Helical CBCT (PendingAuto in scan_session.json overridden by Direct mode)
    // -------------------------------------------------------------------------
    auto runCbctDirectCase = [&](bool txEnabled, double corResidualPx) {
        const int rawW = 88, rawH = 64;
        const int roiX = 4, roiY = 12, roiW = 80, roiH = 48;
        // flipY=true: raw mid=(43.5, 31.5) -> flipY: (43.5, 31.5) -> -ROI[4,12] = (39.5, 19.5)
        const double expectedOutU = 39.5;
        const double expectedOutV = 19.5;

        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0; g.sddMm = 400.0;
        g.detCols = roiW; g.detRows = roiH;
        g.pixelWidthMm = 1.0; g.pixelHeightMm = 1.0;
        g.voxelWidthMm = 0.5; g.voxelHeightMm = 0.5;
        g.uCorPx = expectedOutU + corResidualPx;
        g.vCenterPx = expectedOutV;
        g.totalFrames = 48; g.projsPerTurn = 48; g.angularSpanDeg = 360.0;
        if (txEnabled) {
            g.txOffset.enabled = true;
            g.txOffset.txCenterMm = 120.0;
            g.txOffset.txActualMm = 130.0;
            g.txOffset.txSignToDetectorU = 1;
            g.offsetScan = true;
        }

        const ReconRoiBox roi{-16.0, 16.0, -16.0, 16.0, -2.0, 2.0};
        const int nx = roi.nx(g.voxelWidthMm), ny = roi.ny(g.voxelWidthMm), nz = roi.nz(g.voxelHeightMm);
        const auto phantom = makeCylinderPinPhantom(nx, ny, nz, roi.xMinMm, roi.yMinMm, roi.zMinMm,
                                                    g.voxelWidthMm, g.voxelHeightMm, 13.0, 5.0, -3.5);
        LeapReconBackend cpuLeap(/*forceCpu=*/true);
        const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, roi, phantom, HardwareProfile::CpuOnly);
        ASSERT_TRUE(fp.ok) << fp.errorText.toStdString();

        QTemporaryDir runDir, outOnline, outOffline, outPause;
        ASSERT_TRUE(runDir.isValid() && outOnline.isValid() && outOffline.isValid() && outPause.isValid());
        // Write scan_session.json with PendingAuto and NO PP arrays (old archive!), untouched on disk!
        auto w = makeMinimalSession(runDir.path(), rawW, rawH, QJsonArray{roiX, roiY, roiW, roiH},
                                    QStringLiteral("PendingAuto"), false, false, {}, {},
                                    txEnabled, corResidualPx, 0, false, true, 1, 1, 1.0);
        // Patch plannedProjectionCount to 48 in scan_session.json
        {
            QFile sf(QDir(runDir.path()).filePath(QStringLiteral("scan_session.json")));
            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
            QJsonObject obj = QJsonDocument::fromJson(sf.readAll()).object();
            sf.close();
            QJsonObject pt = obj.value(QStringLiteral("plannedTrajectory")).toObject();
            pt.insert(QStringLiteral("plannedProjectionCount"), 48);
            pt.insert(QStringLiteral("projsPerTurn"), 48);
            obj.insert(QStringLiteral("plannedTrajectory"), pt);
            w.writeSessionJson(obj);
        }
        const QString origSessionSha = w.sessionSha256;

        const std::size_t frameN = static_cast<std::size_t>(roiH) * roiW;
        const auto angles = g.effectiveAnglesDeg();
        for (int i = 0; i < 48; ++i) {
            std::vector<float> f(fp.projections.begin() + static_cast<std::size_t>(i) * frameN,
                                 fp.projections.begin() + static_cast<std::size_t>(i + 1) * frameN);
            w.appendProjectionFloat32Raw(i + 1, f, roiW, roiH, angles[static_cast<std::size_t>(i)],
                                         0.0, 0.0, txEnabled ? 130.0 : 120.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), 48, true);

        // 1) Online session with AcquisitionGeometryDirect: locked immediately on frame 1, ZERO searches!
        auto srcOn = std::make_shared<CommittedStreamProjectionSource>(
            PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
        QString err;
        ASSERT_TRUE(srcOn->open(runDir.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsOn;
        optsOn.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        optsOn.hardwareProfile = HardwareProfile::CpuOnly;
        optsOn.exportOpts.outputDir = outOnline.path();
        optsOn.maxViewsPerIncrementalUnit = 16;

        LeapIncrementalReconSession sOn;
        ASSERT_TRUE(sOn.open(srcOn, roi, optsOn, &err)) << err.toStdString();
        EXPECT_EQ(sOn.state(), SessionRunState::Active); // Locked immediately, NOT WaitingForCor!
        EXPECT_EQ(sOn.progress().corRecord.centerSource, CorCenterSource::AcquisitionGeometryRawMidpoint);
        EXPECT_EQ(sOn.progress().corRecord.autoCorSearchInvocationCount, 0);
        if (std::abs(corResidualPx) <= 1e-6) {
            EXPECT_TRUE(sOn.progress().corRecord.note.contains(QStringLiteral("geometric assumption")));
        }

        const auto stOn = sOn.stepIncremental();
        ASSERT_TRUE(stOn.ok);
        EXPECT_EQ(stOn.progress.corRecord.autoCorSearchInvocationCount, 0);
        const auto finOn = sOn.finalizeAndVerify();
        ASSERT_TRUE(finOn.ok && finOn.publishable) << finOn.errorText.toStdString();
        EXPECT_EQ(finOn.progress.corRecord.autoCorSearchInvocationCount, 0);
        EXPECT_FALSE(finOn.confirmedHistoricalCor.valid); // Direct mode does not pollute verified auto-COR history
        EXPECT_EQ(finOn.progress.corRecord.centerSource, CorCenterSource::AcquisitionGeometryRawMidpoint);

        // Verify scan_session.json was NEVER mutated on disk!
        {
            QFile sf(QDir(runDir.path()).filePath(QStringLiteral("scan_session.json")));
            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
            EXPECT_EQ(sha256Hex(sf.readAll()), origSessionSha);
        }

        // 2) Offline source with AcquisitionGeometryDirect -> exact parity with Online!
        auto srcOff = std::make_shared<OfflineDatasetProjectionSource>(
            false, PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
        ASSERT_TRUE(srcOff->open(runDir.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsOff = optsOn;
        optsOff.exportOpts.outputDir = outOffline.path();
        LeapIncrementalReconSession sOff;
        ASSERT_TRUE(sOff.open(srcOff, roi, optsOff, &err)) << err.toStdString();
        const auto finOff = sOff.finalizeAndVerify();
        ASSERT_TRUE(finOff.ok && finOff.publishable) << finOff.errorText.toStdString();
        EXPECT_EQ(finOff.progress.corRecord.autoCorSearchInvocationCount, 0);

        std::vector<float> midOn, midOff;
        ASSERT_TRUE(sOn.copySliceFloat32(nz / 2, &midOn));
        ASSERT_TRUE(sOff.copySliceFloat32(nz / 2, &midOff));
        const CompareMetrics cmOnOff = compareVolumes(midOn, midOff);
        EXPECT_LT(cmOnOff.maxAbs, 1e-6);

        // 3) Pause/Resume checkpoint binding + policy-switch Conflict rejection!
        auto srcP = std::make_shared<CommittedStreamProjectionSource>(
            PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
        ASSERT_TRUE(srcP->open(runDir.path(), &err)) << err.toStdString();
        IncrementalSessionOptions optsP = optsOn;
        optsP.exportOpts.outputDir = outPause.path();
        optsP.taskId = QStringLiteral("direct_pause_task");
        optsP.maxViewsPerIncrementalUnit = 16;
        {
            LeapIncrementalReconSession sP1;
            ASSERT_TRUE(sP1.open(srcP, roi, optsP, &err)) << err.toStdString();
            sP1.requestPause(QStringLiteral("test_yield"));
            const auto stP = sP1.stepIncremental();
            ASSERT_TRUE(stP.ok);
            EXPECT_EQ(stP.state, SessionRunState::Paused);
            EXPECT_EQ(stP.progress.corRecord.autoCorSearchInvocationCount, 0);
        }
        // Switching centerPolicy to AutoCalibrate across resume MUST fail with Conflict!
        {
            IncrementalSessionOptions optsWrong = optsP;
            optsWrong.centerPolicy = ReconCenterPolicy::AutoCalibrate;
            LeapIncrementalReconSession sBad;
            QString conflictErr;
            EXPECT_FALSE(sBad.open(srcP, roi, optsWrong, &conflictErr));
            EXPECT_FALSE(conflictErr.isEmpty());
        }
        // Resuming with identical AcquisitionGeometryDirect succeeds with zero searches and identical slice!
        {
            LeapIncrementalReconSession sP2;
            ASSERT_TRUE(sP2.open(srcP, roi, optsP, &err)) << err.toStdString();
            ASSERT_TRUE(sP2.resumeFromPause(&err)) << err.toStdString();
            ASSERT_TRUE(sP2.stepIncremental().ok);
            const auto finP = sP2.finalizeAndVerify();
            ASSERT_TRUE(finP.ok && finP.publishable) << finP.errorText.toStdString();
            EXPECT_EQ(finP.progress.corRecord.autoCorSearchInvocationCount, 0);
            std::vector<float> midPause;
            ASSERT_TRUE(sP2.copySliceFloat32(nz / 2, &midPause));
            EXPECT_LT(compareVolumes(midOn, midPause).maxAbs, 1e-6);
        }
    };

    runCbctDirectCase(/*txEnabled=*/false, /*corResidualPx=*/+1.25);
    runCbctDirectCase(/*txEnabled=*/true, /*corResidualPx=*/0.0);

    // 4) Helical CBCT with PendingAuto overridden by AcquisitionGeometryDirect:
    //    calibrated raw PP priority + asymmetric vertical crop + zero search count + matches LockedManual!
    {
        QTemporaryDir hDir, hOutDirect, hOutLocked;
        ASSERT_TRUE(hDir.isValid() && hOutDirect.isValid() && hOutLocked.isValid());
        const int nHel = 72, detCols = 48, detRows = 32;
        const std::vector<float> dummyProj(static_cast<std::size_t>(detCols) * detRows, 0.05f);
        // Raw 56x48, ROI=[4, 10, 48, 32], calibrated raw PP=(28.5, 22.0) -> out=(24.5, 12.0), residual=+0.75
        QJsonObject hSess{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), QStringLiteral("hel_direct_mode")},
            {QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT")},
            {QStringLiteral("plannedTrajectory"),
             QJsonObject{{QStringLiteral("plannedProjectionCount"), nHel},
                         {QStringLiteral("projsPerTurn"), 36},
                         {QStringLiteral("plannedStartAngleDeg"), 0.0},
                         {QStringLiteral("plannedAngularSpanDeg"), 720.0},
                         {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                         {QStringLiteral("helical"),
                          QJsonObject{{QStringLiteral("enabled"), true},
                                      {QStringLiteral("plannedPitchMmPerTurn"), 12.0},
                                      {QStringLiteral("plannedTurns"), 2.0},
                                      {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                                      {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                                      {QStringLiteral("szOriginMm"), 100.0},
                                      {QStringLiteral("dzOriginMm"), 102.0},
                                      {QStringLiteral("szToObjectZSign"), 1}}}}},
            {QStringLiteral("geometry"),
             QJsonObject{{QStringLiteral("geomCalibVersion"), QStringLiteral("cal-h-direct")},
                         {QStringLiteral("sodMm"), 200.0},
                         {QStringLiteral("sddMm"), 400.0},
                         {QStringLiteral("detector"),
                          QJsonObject{{QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
                                      {QStringLiteral("modeId"), QStringLiteral("M0")},
                                      {QStringLiteral("binX"), 1},
                                      {QStringLiteral("binY"), 1},
                                      {QStringLiteral("rawWidth"), 56},
                                      {QStringLiteral("rawHeight"), 48},
                                      {QStringLiteral("pixelWidthMm"), 1.0},
                                      {QStringLiteral("pixelHeightMm"), 1.0},
                                      {QStringLiteral("clockwiseDegrees"), 0},
                                      {QStringLiteral("flipX"), false},
                                      {QStringLiteral("flipY"), false},
                                      {QStringLiteral("roi"), QJsonArray{4, 10, detCols, detRows}},
                                      {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{28.5, 22.0}},
                                      {QStringLiteral("principalPointOutputPx"), QJsonArray{24.5, 12.0}},
                                      {QStringLiteral("corInitMode"), QStringLiteral("PendingAuto")},
                                      {QStringLiteral("corResidualPx"), 0.75}}}}},
            {QStringLiteral("intensity"),
             QJsonObject{{QStringLiteral("domain"), QStringLiteral("LineIntegral")},
                         {QStringLiteral("pixelType"), QStringLiteral("Float32")},
                         {QStringLiteral("storageContainer"), QStringLiteral("raw")},
                         {QStringLiteral("appliedCorrections"),
                          QJsonObject{{QStringLiteral("offsetApplied"), true},
                                      {QStringLiteral("gainApplied"), true},
                                      {QStringLiteral("defectMapApplied"), true}}}}}};
        SessionWriterHelper wH{hDir.path()};
        wH.writeSessionJson(hSess);
        for (int i = 0; i < nHel; ++i) {
            const double sz = 100.0 + static_cast<double>(i) * (12.0 / 36.0);
            wH.appendProjectionFloat32Raw(i + 1, dummyProj, detCols, detRows,
                                          static_cast<double>(i) * 10.0, sz, sz + 2.0, 120.0,
                                          PoseSource::Measured, true, QStringLiteral("single-f32-v1"), false,
                                          QStringLiteral("HardwareExposureSync"));
        }
        wH.writeFinalJson(QStringLiteral("Completed"), nHel, true);

        auto srcH = std::make_shared<CommittedStreamProjectionSource>(); // Full PP present -> works even with strict open!
        QString err;
        ASSERT_TRUE(srcH->open(hDir.path(), &err)) << err.toStdString();
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};

        IncrementalSessionOptions optsDirect;
        optsDirect.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        optsDirect.hardwareProfile = HardwareProfile::CpuOnly;
        optsDirect.exportOpts.outputDir = hOutDirect.path();
        HelicalIncrementalReconSession sDirect;
        ASSERT_TRUE(sDirect.open(srcH, hRoi, optsDirect, &err)) << err.toStdString();
        EXPECT_EQ(sDirect.state(), SessionRunState::Active); // Immediately locked, NOT WaitingForCor!
        EXPECT_EQ(sDirect.progress().corRecord.centerSource, CorCenterSource::AcquisitionGeometryCalibrated);
        EXPECT_EQ(sDirect.progress().corRecord.autoCorSearchInvocationCount, 0);
        ASSERT_TRUE(sDirect.stepIncremental().ok);
        const auto finD = sDirect.finalizeAndVerify();
        ASSERT_TRUE(finD.ok && finD.publishable) << finD.errorText.toStdString();
        EXPECT_EQ(finD.progress.corRecord.autoCorSearchInvocationCount, 0);
        EXPECT_NEAR(finD.progress.corRecord.solvedCorResidualPx, 0.75, 1e-6);

        // 5) Legacy headerless offline directory MUST fail closed in AcquisitionGeometryDirect mode!
        QTemporaryDir legDir, legOut;
        ASSERT_TRUE(legDir.isValid() && legOut.isValid());
        std::vector<float> legPix(static_cast<std::size_t>(24) * 20, 0.1f);
        for (int i = 0; i < 4; ++i) {
            ASSERT_TRUE(helical::saveSliceTiffUInt16(
                QDir(legDir.path()).filePath(QStringLiteral("f_%1.tiff").arg(i, 4, 10, QLatin1Char('0'))),
                legPix.data(), 24, 20, 0.5, 0.0f, 1.0f));
        }
        auto legSrc = std::make_shared<OfflineDatasetProjectionSource>(
            false, PrincipalPointResolutionMode::AllowRawSizeMidpointFallback);
        ASSERT_TRUE(legSrc->open(legDir.path(), &err)) << err.toStdString();
        IncrementalSessionOptions legOpts;
        legOpts.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        legOpts.exportOpts.outputDir = legOut.path();
        LeapIncrementalReconSession sLeg;
        QString legErr;
        EXPECT_FALSE(sLeg.open(legSrc, ReconRoiBox{-4, 4, -4, 4, -1, 1}, legOpts, &legErr));
        EXPECT_FALSE(legErr.isEmpty());
    }
}

TEST(CtReconStreaming, SessionV1BatchAndOfficialExportGateRejectsAll17AnomaliesAndPreservesMixedTx) {
    // Reproduces PR #21 review 6541156575 Blocker 1 (all 17 anomalous v1 inputs + mid-run tamper +
    // non-bypass across all center policies) AND Blocker 2 (mixed TX + Circular batch queue).
    const int rawW = 80, rawH = 64;
    const int roiX = 0, roiY = 16, roiW = 80, roiH = 48;
    const int nViews = 60;
    const double i0Val = 40000.0;
    const ReconRoiBox manualRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = manualRoi.nx(0.5), ny = manualRoi.ny(0.5), nz = manualRoi.nz(0.5);
    ASSERT_EQ(nz, 12);

    const auto phantom = makeCylinderPinPhantom(nx, ny, nz, manualRoi.xMinMm, manualRoi.yMinMm, manualRoi.zMinMm,
                                                0.5, 0.5, 14.0, 6.0, -4.0);
    LeapReconBackend cpuLeap(/*forceCpu=*/true);

    auto buildCleanArchive = [&](const QString &dir, bool txEnabled, double txOffsetMm,
                                 const std::vector<float> &projAtt,
                                 bool omitFinal, bool aborted, bool swapFrame6With10,
                                 int committedFrames, bool untrustedPose, bool txDriftFrame20,
                                 bool stationCalibrated, bool omitAirI0) {
        QJsonObject det{
            {QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
            {QStringLiteral("modeId"), QStringLiteral("M0")},
            {QStringLiteral("binX"), 1},
            {QStringLiteral("binY"), 1},
            {QStringLiteral("rawWidth"), rawW},
            {QStringLiteral("rawHeight"), rawH},
            {QStringLiteral("basePixelWidthMm"), 1.0},
            {QStringLiteral("basePixelHeightMm"), 1.0},
            {QStringLiteral("pixelWidthMm"), 1.0},
            {QStringLiteral("pixelHeightMm"), 1.0},
            {QStringLiteral("clockwiseDegrees"), 0},
            {QStringLiteral("flipX"), false},
            {QStringLiteral("flipY"), false},
            {QStringLiteral("roi"), QJsonArray{roiX, roiY, roiW, roiH}},
            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{39.5, 31.5}},
            {QStringLiteral("principalPointOutputPx"), QJsonArray{39.5, 15.5}},
            {QStringLiteral("corInitMode"), QStringLiteral("PendingAuto")},
            {QStringLiteral("corResidualPx"), 0.0}};

        QJsonObject geomObj{
            {QStringLiteral("geomCalibVersion"), QStringLiteral("cal-17-v1")},
            {QStringLiteral("sodMm"), 200.0},
            {QStringLiteral("sddMm"), 400.0},
            {QStringLiteral("detector"), det}};
        if (txEnabled) {
            geomObj.insert(QStringLiteral("tx"),
                           QJsonObject{{QStringLiteral("txCenterMm"), 120.0},
                                       {QStringLiteral("txActualMm"), 120.0 + txOffsetMm},
                                       {QStringLiteral("txSignToDetectorU"), 1},
                                       {QStringLiteral("txSignAppliedInOutputCoords"), false},
                                       {QStringLiteral("txPoseSource"), QStringLiteral("Measured")},
                                       {QStringLiteral("txPoseTrusted"), true}});
        }

        QJsonObject intensityObj{
            {QStringLiteral("domain"), QStringLiteral("CorrectedCounts")},
            {QStringLiteral("pixelType"), QStringLiteral("UInt16")},
            {QStringLiteral("storageContainer"), QStringLiteral("tiff")},
            {QStringLiteral("appliedCorrections"),
             QJsonObject{{QStringLiteral("offsetApplied"), true},
                         {QStringLiteral("gainApplied"), true},
                         {QStringLiteral("defectMapApplied"), true}}}};
        if (!omitAirI0) {
            intensityObj.insert(QStringLiteral("calibrationScale"),
                                QJsonObject{{QStringLiteral("effectiveAirI0"), i0Val},
                                            {QStringLiteral("zeroOffset"), 0.0},
                                            {QStringLiteral("scaleSource"), QStringLiteral("CalibrationGainTarget")}});
        }

        QJsonObject root{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), txEnabled ? QStringLiteral("v1_tx") : QStringLiteral("v1_circ")},
            {QStringLiteral("scanKind"), txEnabled ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT")},
            {QStringLiteral("stationCalibrated"), stationCalibrated},
            {QStringLiteral("plannedTrajectory"),
             QJsonObject{{QStringLiteral("plannedProjectionCount"), nViews},
                         {QStringLiteral("projsPerTurn"), nViews},
                         {QStringLiteral("plannedStartAngleDeg"), 0.0},
                         {QStringLiteral("plannedAngularSpanDeg"), 360.0},
                         {QStringLiteral("rotationDir"), QStringLiteral("CW")}}},
            {QStringLiteral("geometry"), geomObj},
            {QStringLiteral("intensity"), intensityObj},
            {QStringLiteral("validationPolicy"),
             QJsonObject{{QStringLiteral("txDriftToleranceMm"), 0.05}}}};

        SessionWriterHelper w{dir};
        w.writeSessionJson(root);
        const std::size_t frameN = static_cast<std::size_t>(roiH) * roiW;
        for (int i = 0; i < committedFrames; ++i) {
            const QString rel = QStringLiteral("Projections/Proj_%1.tif").arg(i + 1, 6, 10, QLatin1Char('0'));
            const QString absPath = QDir(dir).filePath(rel);
            QDir().mkpath(QFileInfo(absPath).absolutePath());
            std::vector<float> scaled(frameN, 0.0f);
            for (std::size_t k = 0; k < frameN; ++k) {
                const float att = projAtt[static_cast<std::size_t>(i) * frameN + k];
                scaled[k] = static_cast<float>(std::clamp(i0Val * std::exp(-static_cast<double>(att)), 1.0, 65535.0));
            }
            ASSERT_TRUE(helical::saveSliceTiffUInt16(absPath, scaled.data(), roiW, roiH, 1.0, 0.0f, 65535.0f));
            QFile tf(absPath);
            ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
            const QByteArray tiffBytes = tf.readAll();
            tf.close();

            CommittedProjectionRecord r;
            r.schemaVersion = 1;
            r.runId = w.runId;
            r.projectionIndex = i + 1;
            r.sourceFrameFirst = i + 1;
            r.sourceFrameLast = i + 1;
            r.averagedFrames = 1;
            r.aggregationVersion = QStringLiteral("single-u16-v1");
            r.relativePath = rel;
            r.pixelFormat = QStringLiteral("UInt16");
            r.storageContainer = QStringLiteral("tiff");
            r.width = roiW;
            r.height = roiH;
            r.byteLength = tiffBytes.size();
            r.sha256 = sha256Hex(tiffBytes);
            r.appliedCorrections = {true, true, true};
            r.cumulativeAngleDeg = static_cast<double>(i) * 6.0;
            r.txMm = (txEnabled ? (120.0 + txOffsetMm) : 0.0) + ((txDriftFrame20 && i == 19) ? 1.0 : 0.0);
            r.poseSource = PoseSource::Measured;
            r.poseTrusted = !(untrustedPose && i == 5);
            r.timeSource = QStringLiteral("HardwareExposureSync");
            w.committed.push_back(r);

            QJsonObject lineObj{
                {QStringLiteral("schemaVersion"), 1},
                {QStringLiteral("runId"), r.runId},
                {QStringLiteral("projectionIndex"), r.projectionIndex},
                {QStringLiteral("sourceFrameRange"), QJsonArray{r.sourceFrameFirst, r.sourceFrameLast}},
                {QStringLiteral("averagedFrames"), 1},
                {QStringLiteral("aggregationVersion"), r.aggregationVersion},
                {QStringLiteral("relativePath"), r.relativePath},
                {QStringLiteral("pixelFormat"), r.pixelFormat},
                {QStringLiteral("storageContainer"), r.storageContainer},
                {QStringLiteral("width"), r.width},
                {QStringLiteral("height"), r.height},
                {QStringLiteral("byteLength"), r.byteLength},
                {QStringLiteral("sha256"), r.sha256},
                {QStringLiteral("appliedCorrections"),
                 QJsonObject{{QStringLiteral("offsetApplied"), true},
                             {QStringLiteral("gainApplied"), true},
                             {QStringLiteral("defectMapApplied"), true}}},
                {QStringLiteral("cumulativeAngleDeg"), r.cumulativeAngleDeg},
                {QStringLiteral("szMm"), 0.0},
                {QStringLiteral("dzMm"), 0.0},
                {QStringLiteral("txMm"), r.txMm},
                {QStringLiteral("poseSource"), QStringLiteral("Measured")},
                {QStringLiteral("poseTrusted"), r.poseTrusted},
                {QStringLiteral("timeSource"), r.timeSource}};
            QFile jf(QDir(dir).filePath(QStringLiteral("projections.committed.jsonl")));
            ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
            jf.write(QJsonDocument(lineObj).toJson(QJsonDocument::Compact) + "\n");
        }
        if (swapFrame6With10 && committedFrames >= 10) {
            const QString p6 = QDir(dir).filePath(QStringLiteral("Projections/Proj_000006.tif"));
            const QString p10 = QDir(dir).filePath(QStringLiteral("Projections/Proj_000010.tif"));
            QFile f10(p10);
            ASSERT_TRUE(f10.open(QIODevice::ReadOnly));
            const QByteArray b10 = f10.readAll();
            writeBytesChecked(p6, b10);
        }
        if (!omitFinal) {
            w.writeFinalJson(aborted ? QStringLiteral("Aborted") : QStringLiteral("Completed"),
                             committedFrames, !aborted);
        }
    };

    auto makeProjForMode = [&](bool txEnabled, double txOffsetMm) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0; g.sddMm = 400.0;
        g.detCols = roiW; g.detRows = roiH;
        g.pixelWidthMm = 1.0; g.pixelHeightMm = 1.0;
        g.voxelWidthMm = 0.5; g.voxelHeightMm = 0.5;
        g.uCorPx = 39.5; g.vCenterPx = 15.5;
        g.totalFrames = nViews; g.projsPerTurn = nViews; g.angularSpanDeg = 360.0;
        if (txEnabled) {
            g.txOffset.enabled = true;
            g.txOffset.txCenterMm = 120.0;
            g.txOffset.txActualMm = 120.0 + txOffsetMm;
            g.txOffset.txSignToDetectorU = 1;
            g.offsetScan = true;
        }
        const ForwardProjectResult fp = cpuLeap.forwardProjectVolume(g, manualRoi, phantom, HardwareProfile::CpuOnly);
        EXPECT_TRUE(fp.ok);
        return fp.projections;
    };

    const std::vector<float> projCirc = makeProjForMode(false, 0.0);
    const std::vector<float> projTx10 = makeProjForMode(true, 10.0);
    const std::vector<float> projTx25 = makeProjForMode(true, 25.0);

    auto assertZeroOfficialArtifacts = [](const QString &outDir, const char *label) {
        const QDir d(outDir);
        const QStringList tiffs = d.entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files);
        EXPECT_TRUE(tiffs.isEmpty()) << label << " wrote unexpected TIFFs: " << tiffs.size();
        EXPECT_FALSE(QFileInfo::exists(d.filePath(QStringLiteral("recon_metadata.json"))))
            << label << " wrote unexpected recon_metadata.json";
    };

    // 1) All 17 anomaly cases MUST be rejected by runReconBatchQueue with 0 TIFFs & 0 recon_metadata.json,
    //    even when batch darkFlatTemplate specifies FixedScalar I0=40000!
    struct AnomalyCase {
        const char *name;
        bool txEnabled;
        double txOffsetMm;
        bool omitFinal;
        bool aborted;
        bool swap6With10;
        int committedFrames;
        bool untrustedPose;
        bool txDrift20;
        bool stationCal;
        bool omitI0;
    };
    std::vector<AnomalyCase> cases;
    for (const bool tx : {false, true}) {
        const double off = tx ? 10.0 : 0.0;
        cases.push_back({tx ? "tx_no_final" : "circ_no_final", tx, off, true, false, false, 60, false, false, true, false});
        cases.push_back({tx ? "tx_aborted" : "circ_aborted", tx, off, false, true, false, 60, false, false, true, false});
        cases.push_back({tx ? "tx_swap6" : "circ_swap6", tx, off, false, false, true, 60, false, false, true, false});
        cases.push_back({tx ? "tx_30of60" : "circ_30of60", tx, off, true, false, false, 30, false, false, true, false});
        cases.push_back({tx ? "tx_untrusted_pose" : "circ_untrusted_pose", tx, off, false, false, false, 60, true, false, true, false});
        cases.push_back({tx ? "tx_drift20" : "circ_drift20", tx, off, false, false, false, 60, false, true, true, false});
        cases.push_back({tx ? "tx_uncal_station" : "circ_uncal_station", tx, off, false, false, false, 60, false, false, false, false});
        cases.push_back({tx ? "tx_missing_i0" : "circ_missing_i0", tx, off, false, false, false, 60, false, false, true, true});
    }
    cases.push_back({"tx_25mm_axis_outside_roi", true, 25.0, false, false, false, 60, false, false, true, false});
    ASSERT_EQ(cases.size(), 17u);

    BatchQueueOptions bOpts;
    bOpts.hardwareProfile = HardwareProfile::CpuOnly;
    bOpts.preferredBackend = ReconBackendKind::LeapCpu;
    bOpts.exportTemplate.bitDepth = OutputBitDepth::UInt16;
    bOpts.darkFlatTemplate.airMode = AirFieldMode::FixedScalar;
    bOpts.darkFlatTemplate.airFixedValue = i0Val; // Must NEVER mask missing v1 calibrationScale.effectiveAirI0!
    bOpts.cbctOffsetScan = false;

    for (const auto &c : cases) {
        QTemporaryDir runDir, outDir;
        ASSERT_TRUE(runDir.isValid() && outDir.isValid());
        const auto &proj = (!c.txEnabled) ? projCirc : (c.txOffsetMm > 15.0 ? projTx25 : projTx10);
        buildCleanArchive(runDir.path(), c.txEnabled, c.txOffsetMm, proj,
                          c.omitFinal, c.aborted, c.swap6With10, c.committedFrames,
                          c.untrustedPose, c.txDrift20, c.stationCal, c.omitI0);

        BatchQueueItem it;
        it.inputDir = runDir.path();
        it.outputDir = outDir.path();
        it.enabled = true;
        it.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        it.autoCor = false;
        it.autoRoi = false;
        it.manualRoi = manualRoi;

        const BatchQueueSummary sum = runReconBatchQueue({it}, bOpts);
        EXPECT_EQ(sum.completedItems, 0) << "Anomaly unexpectedly completed: " << c.name;
        EXPECT_EQ(sum.failedItems, 1) << "Anomaly did not fail: " << c.name;
        EXPECT_EQ(sum.items[0].slicesWritten, 0) << c.name;
        assertZeroOfficialArtifacts(outDir.path(), c.name);
    }

    // 1b) Verify anomalies cannot be bypassed via AutoCalibrate or ManualFixed either!
    {
        QTemporaryDir abDir, outAuto, outMan;
        ASSERT_TRUE(abDir.isValid() && outAuto.isValid() && outMan.isValid());
        buildCleanArchive(abDir.path(), true, 10.0, projTx10, false, true, false, 60, false, false, true, false);
        for (const auto pol : {ReconCenterPolicy::AutoCalibrate, ReconCenterPolicy::ManualFixed}) {
            BatchQueueItem it;
            it.inputDir = abDir.path();
            it.outputDir = (pol == ReconCenterPolicy::AutoCalibrate) ? outAuto.path() : outMan.path();
            it.enabled = true;
            it.centerPolicy = pol;
            it.autoCor = (pol == ReconCenterPolicy::AutoCalibrate);
            it.manualCorPx = 39.5;
            it.autoRoi = false;
            it.manualRoi = manualRoi;
            const BatchQueueSummary sum = runReconBatchQueue({it}, bOpts);
            EXPECT_EQ(sum.completedItems, 0);
            assertZeroOfficialArtifacts(it.outputDir, "non_direct_aborted");
        }
    }

    // 2) Mixed TX (tau=10, offsetScan=true) + Circular (tau=0, offsetScan=false) valid archives:
    //    Verify applySharedTemplatePreservingScanHardware + default non-custom template + batch execution + metadata!
    {
        QTemporaryDir txDir, circDir, outTx, outCirc, outTxDefault;
        ASSERT_TRUE(txDir.isValid() && circDir.isValid() && outTx.isValid() && outCirc.isValid() && outTxDefault.isValid());
        buildCleanArchive(txDir.path(), true, 10.0, projTx10, false, false, false, 60, false, false, true, false);
        buildCleanArchive(circDir.path(), false, 0.0, projCirc, false, false, false, 60, false, false, true, false);

        const ReconDatasetInfo txProbe = scanReconDataset(txDir.path());
        const ReconDatasetInfo circProbe = scanReconDataset(circDir.path());
        ASSERT_TRUE(txProbe.valid && txProbe.isSessionV1Archive);
        ASSERT_TRUE(circProbe.valid && circProbe.isSessionV1Archive);

        // Simulate Studio Apply-to-All from TX template (tau=10, offsetScan=true, Direct)
        ReconGeometry txTemplate = txProbe.detectedGeometry;
        txTemplate.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        ReconGeometry txApplied, circApplied;
        applySharedTemplatePreservingScanHardware(txTemplate, txProbe, &txApplied);
        applySharedTemplatePreservingScanHardware(txTemplate, circProbe, &circApplied);
        EXPECT_NEAR(txApplied.txOffset.effectiveTauMm(), 10.0, 1e-6);
        EXPECT_TRUE(txApplied.offsetScan);
        EXPECT_NEAR(circApplied.txOffset.effectiveTauMm(), 0.0, 1e-6);
        EXPECT_FALSE(circApplied.offsetScan);

        // Execute mixed queue (custom after Apply-to-All) + non-custom default template (cbctOffsetScan=false)
        BatchQueueItem txItem, circItem, txDefaultItem;
        txItem.inputDir = txDir.path();
        txItem.outputDir = outTx.path();
        txItem.useCustomGeometry = true;
        txItem.customGeometry = txApplied;
        txItem.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        txItem.autoCor = false;
        txItem.autoRoi = false;
        txItem.manualRoi = manualRoi;

        circItem.inputDir = circDir.path();
        circItem.outputDir = outCirc.path();
        circItem.useCustomGeometry = true;
        circItem.customGeometry = circApplied;
        circItem.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        circItem.autoCor = false;
        circItem.autoRoi = false;
        circItem.manualRoi = manualRoi;

        txDefaultItem.inputDir = txDir.path();
        txDefaultItem.outputDir = outTxDefault.path();
        txDefaultItem.useCustomGeometry = false; // Default template with cbctOffsetScan=false!
        txDefaultItem.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        txDefaultItem.autoCor = false;
        txDefaultItem.autoRoi = false;
        txDefaultItem.manualRoi = manualRoi;

        const BatchQueueSummary sum = runReconBatchQueue({txItem, circItem, txDefaultItem}, bOpts);
        ASSERT_EQ(sum.completedItems, 3)
            << sum.items[0].errorText.toStdString() << " | "
            << sum.items[1].errorText.toStdString() << " | "
            << sum.items[2].errorText.toStdString();
        for (const auto &r : sum.items) {
            EXPECT_EQ(r.slicesWritten, 12);
            EXPECT_EQ(r.vCenterSearchCalls, 0);
            EXPECT_EQ(r.corSearchCalls, 0);
        }

        auto readMeta = [](const QString &dir) {
            QFile f(QDir(dir).filePath(QStringLiteral("recon_metadata.json")));
            EXPECT_TRUE(f.open(QIODevice::ReadOnly));
            return QJsonDocument::fromJson(f.readAll()).object();
        };
        const QJsonObject mTx = readMeta(outTx.path());
        const QJsonObject mCirc = readMeta(outCirc.path());
        const QJsonObject mTxDef = readMeta(outTxDefault.path());

        EXPECT_EQ(mTx.value(QStringLiteral("centerPolicy")).toString(), QStringLiteral("AcquisitionGeometryDirect"));
        EXPECT_NEAR(mTx.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 10.0, 1e-6);
        EXPECT_TRUE(mTx.value(QStringLiteral("offsetScan")).toBool());

        EXPECT_EQ(mCirc.value(QStringLiteral("centerPolicy")).toString(), QStringLiteral("AcquisitionGeometryDirect"));
        EXPECT_NEAR(mCirc.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 0.0, 1e-6);
        EXPECT_FALSE(mCirc.value(QStringLiteral("offsetScan")).toBool());

        EXPECT_NEAR(mTxDef.value(QStringLiteral("txEffectiveTauMm")).toDouble(), 10.0, 1e-6);
        EXPECT_TRUE(mTxDef.value(QStringLiteral("offsetScan")).toBool());
    }
}

TEST(CtReconStreaming, SessionV1ManualVCenterVoxelAndRecipeParityWithDigestConflict) {
    // Reproduces PR #21 review 6541726490 High-Priority #2 (manual fixed vCenterPx across session/
    // coverage/digest/export/metadata + checkpoint conflict) AND High-Priority #3 (voxel size 0.5->1.0,
    // projectorModel, and shortScanMode parity between preview, official export, and digest).
    const int rawW = 80, rawH = 64;
    const int roiX = 0, roiY = 16, roiW = 80, roiH = 48;
    const int nViews = 36;
    const double i0Val = 40000.0;
    const ReconRoiBox manualRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = manualRoi.nx(0.5), ny = manualRoi.ny(0.5), nz = manualRoi.nz(0.5);
    ASSERT_EQ(nx, 80);
    ASSERT_EQ(ny, 80);
    ASSERT_EQ(nz, 12);

    // Build an axially asymmetric phantom (bright off-midplane disc on z > 0.5 mm) so shifting vCenterPx
    // produces a clear, measurable slice shift!
    std::vector<float> phantom(static_cast<std::size_t>(nz) * ny * nx, 0.0f);
    for (int iz = 0; iz < nz; ++iz) {
        const double z = manualRoi.zMinMm + (iz + 0.5) * 0.5;
        for (int iy = 0; iy < ny; ++iy) {
            const double y = manualRoi.yMinMm + (iy + 0.5) * 0.5;
            for (int ix = 0; ix < nx; ++ix) {
                const double x = manualRoi.xMinMm + (ix + 0.5) * 0.5;
                float mu = 0.0f;
                if (x * x + y * y <= 12.0 * 12.0 && z >= -2.5 && z <= 2.5) mu = 0.025f;
                if ((x - 4.0) * (x - 4.0) + (y + 3.0) * (y + 3.0) <= 5.0 * 5.0 && z >= 0.5 && z <= 2.5) mu = 0.09f;
                phantom[(static_cast<std::size_t>(iz) * ny + iy) * nx + ix] = mu;
            }
        }
    }

    LeapReconBackend cpuLeap(/*forceCpu=*/true);
    auto makeFwd = [&](bool tx, double spanDeg, int views) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0;
        g.sddMm = 400.0;
        g.pixelWidthMm = 1.0;
        g.pixelHeightMm = 1.0;
        g.voxelWidthMm = 0.5;
        g.voxelHeightMm = 0.5;
        g.detCols = roiW;
        g.detRows = roiH;
        g.totalFrames = views;
        g.startAngleDeg = 0.0;
        g.angularSpanDeg = spanDeg;
        g.rotationDir = RotationDirection::Clockwise;
        g.verticalFlip = false;
        g.uCorPx = 39.5;
        g.vCenterPx = 15.5;
        if (tx) {
            g.txOffset.enabled = true;
            g.txOffset.txCenterMm = 120.0;
            g.txOffset.txActualMm = 130.0;
            g.txOffset.txSignToDetectorU = 1;
            g.offsetScan = true;
        }
        g.anglesDeg.resize(static_cast<std::size_t>(views));
        for (int i = 0; i < views; ++i) g.anglesDeg[static_cast<std::size_t>(i)] = static_cast<double>(i) * (spanDeg / views);
        return cpuLeap.forwardProjectVolume(g, manualRoi, phantom, HardwareProfile::CpuOnly);
    };

    const auto fpTx = makeFwd(true, 360.0, nViews);
    ASSERT_TRUE(fpTx.ok) << fpTx.errorText.toStdString();

    auto writeV1Archive = [&](const QString &dir, const QString &runId, bool tx, double spanDeg, int views,
                              const std::vector<float> &projAtt) {
        QJsonObject det{
            {QStringLiteral("model"), QStringLiteral("Varex-4343HE")},
            {QStringLiteral("modeId"), QStringLiteral("M0")},
            {QStringLiteral("binX"), 1}, {QStringLiteral("binY"), 1},
            {QStringLiteral("rawWidth"), rawW}, {QStringLiteral("rawHeight"), rawH},
            {QStringLiteral("basePixelWidthMm"), 1.0}, {QStringLiteral("basePixelHeightMm"), 1.0},
            {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
            {QStringLiteral("clockwiseDegrees"), 0},
            {QStringLiteral("flipX"), false}, {QStringLiteral("flipY"), false},
            {QStringLiteral("roi"), QJsonArray{roiX, roiY, roiW, roiH}},
            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{39.5, 31.5}},
            {QStringLiteral("principalPointOutputPx"), QJsonArray{39.5, 15.5}},
            {QStringLiteral("corInitMode"), QStringLiteral("PendingAuto")},
            {QStringLiteral("corResidualPx"), 0.0}};
        QJsonObject geomObj{
            {QStringLiteral("geomCalibVersion"), QStringLiteral("cal-v-vox-v1")},
            {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
            {QStringLiteral("detector"), det}};
        if (tx) {
            geomObj.insert(QStringLiteral("tx"),
                           QJsonObject{{QStringLiteral("txCenterMm"), 120.0},
                                       {QStringLiteral("txActualMm"), 130.0},
                                       {QStringLiteral("txSignToDetectorU"), 1},
                                       {QStringLiteral("txSignAppliedInOutputCoords"), false},
                                       {QStringLiteral("txPoseSource"), QStringLiteral("Measured")},
                                       {QStringLiteral("txPoseTrusted"), true}});
        }
        QJsonObject root{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), runId},
            {QStringLiteral("scanKind"), tx ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT")},
            {QStringLiteral("stationCalibrated"), true},
            {QStringLiteral("plannedTrajectory"),
             QJsonObject{{QStringLiteral("plannedProjectionCount"), views},
                         {QStringLiteral("projsPerTurn"), views},
                         {QStringLiteral("plannedStartAngleDeg"), 0.0},
                         {QStringLiteral("plannedAngularSpanDeg"), spanDeg},
                         {QStringLiteral("rotationDir"), QStringLiteral("CW")}}},
            {QStringLiteral("geometry"), geomObj},
            {QStringLiteral("intensity"),
             QJsonObject{{QStringLiteral("domain"), QStringLiteral("CorrectedCounts")},
                         {QStringLiteral("pixelType"), QStringLiteral("UInt16")},
                         {QStringLiteral("storageContainer"), QStringLiteral("tiff")},
                         {QStringLiteral("calibrationScale"),
                          QJsonObject{{QStringLiteral("effectiveAirI0"), i0Val},
                                      {QStringLiteral("zeroOffset"), 0.0},
                                      {QStringLiteral("scaleSource"), QStringLiteral("CalibrationGainTarget")}}},
                         {QStringLiteral("appliedCorrections"),
                          QJsonObject{{QStringLiteral("offsetApplied"), true},
                                      {QStringLiteral("gainApplied"), true},
                                      {QStringLiteral("defectMapApplied"), true}}}}}};
        SessionWriterHelper w{dir};
        w.writeSessionJson(root);
        const std::size_t frameN = static_cast<std::size_t>(roiH) * roiW;
        for (int i = 0; i < views; ++i) {
            const QString rel = QStringLiteral("Projections/Proj_%1.tif").arg(i + 1, 6, 10, QLatin1Char('0'));
            const QString absPath = QDir(dir).filePath(rel);
            QDir().mkpath(QFileInfo(absPath).absolutePath());
            std::vector<float> scaled(frameN, 0.0f);
            for (std::size_t k = 0; k < frameN; ++k) {
                const float att = projAtt[static_cast<std::size_t>(i) * frameN + k];
                scaled[k] = static_cast<float>(std::clamp(i0Val * std::exp(-static_cast<double>(att)), 1.0, 65535.0));
            }
            ASSERT_TRUE(helical::saveSliceTiffUInt16(absPath, scaled.data(), roiW, roiH, 1.0, 0.0f, 65535.0f));
            QFile tf(absPath);
            ASSERT_TRUE(tf.open(QIODevice::ReadOnly));
            const QByteArray tb = tf.readAll();
            tf.close();
            CommittedProjectionRecord r;
            r.schemaVersion = 1;
            r.runId = w.runId;
            r.projectionIndex = i + 1;
            r.sourceFrameFirst = i + 1;
            r.sourceFrameLast = i + 1;
            r.averagedFrames = 1;
            r.aggregationVersion = QStringLiteral("single-u16-v1");
            r.relativePath = rel;
            r.pixelFormat = QStringLiteral("UInt16");
            r.storageContainer = QStringLiteral("tiff");
            r.width = roiW; r.height = roiH;
            r.byteLength = tb.size();
            r.sha256 = sha256Hex(tb);
            r.appliedCorrections = {true, true, true};
            r.cumulativeAngleDeg = static_cast<double>(i) * (spanDeg / views);
            r.txMm = tx ? 130.0 : 0.0;
            r.poseSource = PoseSource::Measured;
            r.poseTrusted = true;
            r.timeSource = QStringLiteral("HardwareExposureSync");
            w.committed.push_back(r);
            QJsonObject lineObj{
                {QStringLiteral("schemaVersion"), 1},
                {QStringLiteral("runId"), r.runId},
                {QStringLiteral("projectionIndex"), r.projectionIndex},
                {QStringLiteral("sourceFrameRange"), QJsonArray{r.sourceFrameFirst, r.sourceFrameLast}},
                {QStringLiteral("averagedFrames"), 1},
                {QStringLiteral("aggregationVersion"), r.aggregationVersion},
                {QStringLiteral("relativePath"), r.relativePath},
                {QStringLiteral("pixelFormat"), r.pixelFormat},
                {QStringLiteral("storageContainer"), r.storageContainer},
                {QStringLiteral("width"), r.width}, {QStringLiteral("height"), r.height},
                {QStringLiteral("byteLength"), r.byteLength},
                {QStringLiteral("sha256"), r.sha256},
                {QStringLiteral("appliedCorrections"),
                 QJsonObject{{QStringLiteral("offsetApplied"), true},
                             {QStringLiteral("gainApplied"), true},
                             {QStringLiteral("defectMapApplied"), true}}},
                {QStringLiteral("cumulativeAngleDeg"), r.cumulativeAngleDeg},
                {QStringLiteral("szMm"), 0.0}, {QStringLiteral("dzMm"), 0.0},
                {QStringLiteral("txMm"), r.txMm},
                {QStringLiteral("poseSource"), QStringLiteral("Measured")},
                {QStringLiteral("poseTrusted"), true},
                {QStringLiteral("timeSource"), r.timeSource}};
            QFile jf(QDir(dir).filePath(QStringLiteral("projections.committed.jsonl")));
            ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
            jf.write(QJsonDocument(lineObj).toJson(QJsonDocument::Compact) + "\n");
        }
        w.writeFinalJson(QStringLiteral("Completed"), views, true);
    };

    QTemporaryDir txDir;
    ASSERT_TRUE(txDir.isValid());
    writeV1Archive(txDir.path(), QStringLiteral("tx_vvox"), true, 360.0, nViews, fpTx.projections);

    auto readMeta = [](const QString &dir) {
        QFile f(QDir(dir).filePath(QStringLiteral("recon_metadata.json")));
        EXPECT_TRUE(f.open(QIODevice::ReadOnly));
        return QJsonDocument::fromJson(f.readAll()).object();
    };
    auto readFirstSlice = [](const QString &dir, int *outW, int *outH) {
        const auto ds = helical::scanProjectionDataset(dir);
        EXPECT_TRUE(ds.valid && !ds.framePaths.isEmpty()) << ds.errorText.toStdString();
        const int idx = std::min(5, static_cast<int>(ds.framePaths.size()) - 1);
        helical::HelicalGeometryParams hp = ds.detectedParams;
        hp.verticalFlip = false;
        std::vector<float> pix;
        QString err;
        EXPECT_TRUE(helical::loadProjectionFloat32(ds, hp, idx, &pix, &err)) << err.toStdString();
        if (outW) *outW = hp.detCols;
        if (outH) *outH = hp.detRows;
        return pix;
    };

    // 1) ManualFixed: change ONLY vCenterPx 15.5 -> 20.25 with u=40.25, voxel=0.5
    QTemporaryDir outV15, outV20, outDirectV;
    ASSERT_TRUE(outV15.isValid() && outV20.isValid() && outDirectV.isValid());

    ReconGeometry req;
    req.centerPolicy = ReconCenterPolicy::ManualFixed;
    req.uCorPx = 40.25;
    req.vCenterPx = 15.5;
    req.voxelWidthMm = 0.5;
    req.voxelHeightMm = 0.5;

    ReconExportOptions exp;
    exp.bitDepth = OutputBitDepth::UInt16;
    exp.autoEstimateWindow = false;
    exp.floatMin = 0.0f;
    exp.floatMax = 0.12f;
    exp.backend = ReconBackendKind::LeapCpu;

    exp.outputDir = outV15.path();
    const auto rV15 = exportSessionV1OfficialVolume(txDir.path(), req, manualRoi, exp, HardwareProfile::CpuOnly);
    ASSERT_TRUE(rV15.batchResult.ok) << rV15.batchResult.errorText.toStdString();
    EXPECT_EQ(rV15.batchResult.slicesWritten, 12);
    EXPECT_NEAR(rV15.effectiveUCorPx, 40.25, 1e-6);
    EXPECT_NEAR(rV15.effectiveVCenterPx, 15.5, 1e-6);

    req.vCenterPx = 20.25;
    exp.outputDir = outV20.path();
    const auto rV20 = exportSessionV1OfficialVolume(txDir.path(), req, manualRoi, exp, HardwareProfile::CpuOnly);
    ASSERT_TRUE(rV20.batchResult.ok) << rV20.batchResult.errorText.toStdString();
    EXPECT_EQ(rV20.batchResult.slicesWritten, 12);
    EXPECT_NEAR(rV20.effectiveUCorPx, 40.25, 1e-6);
    EXPECT_NEAR(rV20.effectiveVCenterPx, 20.25, 1e-6);

    const QJsonObject mV15 = readMeta(outV15.path());
    const QJsonObject mV20 = readMeta(outV20.path());
    EXPECT_NEAR(mV15.value(QStringLiteral("effectiveUCorPx")).toDouble(), 40.25, 1e-6);
    EXPECT_NEAR(mV15.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 15.5, 1e-6);
    EXPECT_NEAR(mV20.value(QStringLiteral("effectiveUCorPx")).toDouble(), 40.25, 1e-6);
    EXPECT_NEAR(mV20.value(QStringLiteral("effectiveVCenterPx")).toDouble(), 20.25, 1e-6);

    int w15 = 0, h15 = 0, w20 = 0, h20 = 0;
    const auto s15 = readFirstSlice(outV15.path(), &w15, &h15);
    const auto s20 = readFirstSlice(outV20.path(), &w20, &h20);
    ASSERT_EQ(w15, 80); ASSERT_EQ(h15, 80);
    ASSERT_EQ(w20, 80); ASSERT_EQ(h20, 80);
    float maxVDiff = 0.0f;
    for (std::size_t i = 0; i < s15.size(); ++i) maxVDiff = std::max(maxVDiff, std::abs(s15[i] - s20[i]));
    EXPECT_GT(maxVDiff, 500.0f) << "Changing manual fixed v=15.5->20.25 MUST change official exported slices";

    // Direct mode MUST continue locking archive v=15.5 even if requestedGeom.vCenterPx=20.25
    req.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
    req.vCenterPx = 20.25;
    exp.outputDir = outDirectV.path();
    const auto rDirV = exportSessionV1OfficialVolume(txDir.path(), req, manualRoi, exp, HardwareProfile::CpuOnly);
    ASSERT_TRUE(rDirV.batchResult.ok) << rDirV.batchResult.errorText.toStdString();
    EXPECT_NEAR(readMeta(outDirectV.path()).value(QStringLiteral("effectiveVCenterPx")).toDouble(), 15.5, 1e-6);

    // 2) Checkpoint / digest conflict when ONLY manual V changes (15.5 -> 20.25)
    {
        auto src = std::make_shared<CommittedStreamProjectionSource>();
        QString openErr;
        ASSERT_TRUE(src->open(txDir.path(), &openErr)) << openErr.toStdString();
        QTemporaryDir ckOut;
        ASSERT_TRUE(ckOut.isValid());
        IncrementalSessionOptions o1;
        o1.exportOpts = exp;
        o1.exportOpts.outputDir = ckOut.path();
        o1.centerPolicy = ReconCenterPolicy::ManualFixed;
        o1.hasManualUCorOverride = true;
        o1.manualUCorOverridePx = 40.25;
        o1.hasManualVCenterOverride = true;
        o1.manualVCenterOverridePx = 15.5;
        o1.hardwareProfile = HardwareProfile::CpuOnly;
        o1.maxViewsPerIncrementalUnit = 8;

        IncrementalSessionOptions o2 = o1;
        o2.manualVCenterOverridePx = 20.25;
        EXPECT_NE(computeReconOptionsDigestSha256(src->header(), manualRoi, o1),
                  computeReconOptionsDigestSha256(src->header(), manualRoi, o2));

        IncrementalSessionOptions oVox = o1;
        oVox.voxelWidthOverrideMm = 1.0;
        oVox.voxelHeightOverrideMm = 1.0;
        EXPECT_NE(computeReconOptionsDigestSha256(src->header(), manualRoi, o1),
                  computeReconOptionsDigestSha256(src->header(), manualRoi, oVox));

        IncrementalSessionOptions oProj = o1;
        oProj.projectorModel = ProjectorModel::VoxelDriven;
        EXPECT_NE(computeReconOptionsDigestSha256(src->header(), manualRoi, o1),
                  computeReconOptionsDigestSha256(src->header(), manualRoi, oProj));

        IncrementalSessionOptions oShort = o1;
        oShort.shortScanMode = ShortScanMode::ForceOff;
        EXPECT_NE(computeReconOptionsDigestSha256(src->header(), manualRoi, o1),
                  computeReconOptionsDigestSha256(src->header(), manualRoi, oShort));

        LeapIncrementalReconSession s1;
        ASSERT_TRUE(s1.open(src, manualRoi, o1, &openErr)) << openErr.toStdString();
        s1.requestPause(QStringLiteral("test-v-conflict"));
        const auto st = s1.stepIncremental();
        ASSERT_TRUE(st.ok);
        ASSERT_EQ(st.state, SessionRunState::Paused);

        LeapIncrementalReconSession s2;
        QString conflictErr;
        EXPECT_FALSE(s2.open(src, manualRoi, o2, &conflictErr));
        EXPECT_EQ(s2.state(), SessionRunState::Conflict) << conflictErr.toStdString();
    }

    // 3) Voxel size 0.5 -> 1.0 mm parity in BOTH Direct and ManualFixed: 80x80x12 -> 40x40x6
    for (ReconCenterPolicy pol : {ReconCenterPolicy::AcquisitionGeometryDirect, ReconCenterPolicy::ManualFixed}) {
        QTemporaryDir outVox1;
        ASSERT_TRUE(outVox1.isValid());
        ReconGeometry rVox;
        rVox.centerPolicy = pol;
        rVox.uCorPx = 40.25;
        rVox.vCenterPx = 15.5;
        rVox.voxelWidthMm = 1.0;
        rVox.voxelHeightMm = 1.0;
        rVox.projectorModel = ProjectorModel::VoxelDriven;
        exp.outputDir = outVox1.path();
        const auto rOut = exportSessionV1OfficialVolume(txDir.path(), rVox, manualRoi, exp, HardwareProfile::CpuOnly);
        ASSERT_TRUE(rOut.batchResult.ok) << rOut.batchResult.errorText.toStdString();
        EXPECT_EQ(rOut.batchResult.slicesWritten, 6);
        const QJsonObject m = readMeta(outVox1.path());
        EXPECT_NEAR(m.value(QStringLiteral("voxelWidthMm")).toDouble(), 1.0, 1e-6);
        EXPECT_NEAR(m.value(QStringLiteral("voxelHeightMm")).toDouble(), 1.0, 1e-6);
        EXPECT_EQ(m.value(QStringLiteral("sliceWidth")).toInt(), 40);
        EXPECT_EQ(m.value(QStringLiteral("sliceHeight")).toInt(), 40);
        EXPECT_EQ(m.value(QStringLiteral("projectorModel")).toInt(), static_cast<int>(ProjectorModel::VoxelDriven));
        int sw = 0, sh = 0;
        (void)readFirstSlice(outVox1.path(), &sw, &sh);
        EXPECT_EQ(sw, 40);
        EXPECT_EQ(sh, 40);
    }

    // 4) ShortScanMode forwarding (Auto vs ForceOff) on 220-deg short-scan circular v1 archive
    {
        const auto fpShort = makeFwd(false, 220.0, 30);
        ASSERT_TRUE(fpShort.ok);
        QTemporaryDir shortDir, outAuto, outOff;
        ASSERT_TRUE(shortDir.isValid() && outAuto.isValid() && outOff.isValid());
        writeV1Archive(shortDir.path(), QStringLiteral("circ_short"), false, 220.0, 30, fpShort.projections);
        ReconGeometry gS;
        gS.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        gS.voxelWidthMm = 1.0;
        gS.voxelHeightMm = 1.0;
        gS.shortScanMode = ShortScanMode::Auto;
        exp.outputDir = outAuto.path();
        const auto rAuto = exportSessionV1OfficialVolume(shortDir.path(), gS, manualRoi, exp, HardwareProfile::CpuOnly);
        ASSERT_TRUE(rAuto.batchResult.ok) << rAuto.batchResult.errorText.toStdString();
        gS.shortScanMode = ShortScanMode::ForceOff;
        exp.outputDir = outOff.path();
        const auto rOff = exportSessionV1OfficialVolume(shortDir.path(), gS, manualRoi, exp, HardwareProfile::CpuOnly);
        ASSERT_TRUE(rOff.batchResult.ok) << rOff.batchResult.errorText.toStdString();
        EXPECT_EQ(readMeta(outAuto.path()).value(QStringLiteral("shortScanMode")).toInt(), static_cast<int>(ShortScanMode::Auto));
        EXPECT_EQ(readMeta(outOff.path()).value(QStringLiteral("shortScanMode")).toInt(), static_cast<int>(ShortScanMode::ForceOff));
        int wa = 0, ha = 0, wo = 0, ho = 0;
        const auto sa = readFirstSlice(outAuto.path(), &wa, &ha);
        const auto so = readFirstSlice(outOff.path(), &wo, &ho);
        float maxSDiff = 0.0f;
        for (std::size_t i = 0; i < sa.size(); ++i) maxSDiff = std::max(maxSDiff, std::abs(sa[i] - so[i]));
        EXPECT_GT(maxSDiff, 100.0f) << "ShortScanMode Auto vs ForceOff must propagate through v1 bridge";
    }
}

TEST(CtReconStreaming, SessionV1ArchiveIdentitySwapAndBoundaryVZeroRaySliceGate) {
    // Reproduces PR #21 review 6544040379:
    //  1) Blocker #1: same-path archive replacement (different runId AND same runId with modified header)
    //     MUST reject stale export with 0 TIFFs / 0 metadata, while appending frames to the SAME session is allowed.
    //  2) High-Priority #2: boundary manual v=47 (slices 8..12 zero-ray) & v=0 (slices 1..5 zero-ray)
    //     on SOD/SDD=200/400, 80x48, 1 mm, u=40.25, voxel=0.5, XY+-20, Z+-3 MUST block silent publish by default
    //     and expose exact geometric coverage in online, batch, and metadata when explicitly confirmed.
    const int rawW = 80, rawH = 48;
    const int nViews = 36;
    const double i0Val = 40000.0;
    const ReconRoiBox manualRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0};
    const int nx = manualRoi.nx(0.5), ny = manualRoi.ny(0.5), nz = manualRoi.nz(0.5);
    ASSERT_EQ(nz, 12);
    const auto phantom = makeCylinderPinPhantom(nx, ny, nz, manualRoi.xMinMm, manualRoi.yMinMm, manualRoi.zMinMm,
                                                0.5, 0.5, 14.0, 6.0, -4.0);
    LeapReconBackend cpuLeap(/*forceCpu=*/true);

    auto makeFwd = [&](bool tx) {
        ReconGeometry g;
        g.modality = ReconModality::ConeBeam;
        g.sodMm = 200.0; g.sddMm = 400.0;
        g.pixelWidthMm = 1.0; g.pixelHeightMm = 1.0;
        g.voxelWidthMm = 0.5; g.voxelHeightMm = 0.5;
        g.detCols = rawW; g.detRows = rawH;
        g.totalFrames = nViews; g.startAngleDeg = 0.0; g.angularSpanDeg = 360.0;
        g.rotationDir = RotationDirection::Clockwise; g.verticalFlip = false;
        g.uCorPx = 39.5; g.vCenterPx = 23.5;
        if (tx) {
            g.txOffset.enabled = true; g.txOffset.txCenterMm = 120.0;
            g.txOffset.txActualMm = 130.0; g.txOffset.txSignToDetectorU = 1;
            g.offsetScan = true;
        }
        g.anglesDeg.resize(static_cast<std::size_t>(nViews));
        for (int i = 0; i < nViews; ++i) g.anglesDeg[static_cast<std::size_t>(i)] = static_cast<double>(i) * 10.0;
        return cpuLeap.forwardProjectVolume(g, manualRoi, phantom, HardwareProfile::CpuOnly);
    };
    const auto fpTx = makeFwd(true);
    const auto fpCirc = makeFwd(false);
    ASSERT_TRUE(fpTx.ok && fpCirc.ok);

    auto writeArchive = [&](const QString &dir, const QString &runId, bool tx,
                            const std::vector<float> &projAtt, int commitCount, bool writeFinal) {
        QDir(dir).removeRecursively();
        QDir().mkpath(QDir(dir).filePath(QStringLiteral("Projections")));
        QJsonObject det{
            {QStringLiteral("model"), QStringLiteral("Varex")}, {QStringLiteral("modeId"), QStringLiteral("M0")},
            {QStringLiteral("binX"), 1}, {QStringLiteral("binY"), 1},
            {QStringLiteral("rawWidth"), rawW}, {QStringLiteral("rawHeight"), rawH},
            {QStringLiteral("basePixelWidthMm"), 1.0}, {QStringLiteral("basePixelHeightMm"), 1.0},
            {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
            {QStringLiteral("clockwiseDegrees"), 0}, {QStringLiteral("flipX"), false}, {QStringLiteral("flipY"), false},
            {QStringLiteral("roi"), QJsonArray{0, 0, rawW, rawH}},
            {QStringLiteral("opticalPrincipalPointRawPx"), QJsonArray{39.5, 23.5}},
            {QStringLiteral("principalPointOutputPx"), QJsonArray{39.5, 23.5}},
            {QStringLiteral("corInitMode"), QStringLiteral("PendingAuto")},
            {QStringLiteral("corResidualPx"), 0.0}};
        QJsonObject geomObj{
            {QStringLiteral("geomCalibVersion"), QStringLiteral("cal-id-cov")},
            {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
            {QStringLiteral("detector"), det}};
        if (tx) {
            geomObj.insert(QStringLiteral("tx"),
                           QJsonObject{{QStringLiteral("txCenterMm"), 120.0}, {QStringLiteral("txActualMm"), 130.0},
                                       {QStringLiteral("txSignToDetectorU"), 1}, {QStringLiteral("txSignAppliedInOutputCoords"), false},
                                       {QStringLiteral("txPoseSource"), QStringLiteral("Measured")}, {QStringLiteral("txPoseTrusted"), true}});
        }
        QJsonObject root{
            {QStringLiteral("schema"), QStringLiteral("ctstudio-recon-session/v1")},
            {QStringLiteral("schemaVersion"), 1},
            {QStringLiteral("runId"), runId},
            {QStringLiteral("scanKind"), tx ? QStringLiteral("TxOffsetCBCT") : QStringLiteral("CircularCBCT")},
            {QStringLiteral("stationCalibrated"), true},
            {QStringLiteral("plannedTrajectory"),
             QJsonObject{{QStringLiteral("plannedProjectionCount"), nViews}, {QStringLiteral("projsPerTurn"), nViews},
                         {QStringLiteral("plannedStartAngleDeg"), 0.0}, {QStringLiteral("plannedAngularSpanDeg"), 360.0},
                         {QStringLiteral("rotationDir"), QStringLiteral("CW")}}},
            {QStringLiteral("geometry"), geomObj},
            {QStringLiteral("intensity"),
             QJsonObject{{QStringLiteral("domain"), QStringLiteral("CorrectedCounts")},
                         {QStringLiteral("pixelType"), QStringLiteral("UInt16")},
                         {QStringLiteral("storageContainer"), QStringLiteral("tiff")},
                         {QStringLiteral("calibrationScale"), QJsonObject{{QStringLiteral("effectiveAirI0"), i0Val}}},
                         {QStringLiteral("appliedCorrections"),
                          QJsonObject{{QStringLiteral("offsetApplied"), true}, {QStringLiteral("gainApplied"), true}, {QStringLiteral("defectMapApplied"), true}}}}}};
        SessionWriterHelper w{dir};
        w.writeSessionJson(root);
        const std::size_t frameN = static_cast<std::size_t>(rawH) * rawW;
        for (int i = 0; i < commitCount; ++i) {
            const QString rel = QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'));
            const QString abs = QDir(dir).filePath(rel);
            std::vector<float> scaled(frameN, 0.0f);
            for (std::size_t k = 0; k < frameN; ++k) {
                scaled[k] = static_cast<float>(std::clamp(i0Val * std::exp(-static_cast<double>(projAtt[static_cast<std::size_t>(i) * frameN + k])), 1.0, 65535.0));
            }
            ASSERT_TRUE(helical::saveSliceTiffUInt16(abs, scaled.data(), rawW, rawH, 1.0, 0.0f, 65535.0f));
            QFile tf(abs); ASSERT_TRUE(tf.open(QIODevice::ReadOnly)); const QByteArray tb = tf.readAll(); tf.close();
            CommittedProjectionRecord r;
            r.schemaVersion = 1; r.runId = w.runId; r.projectionIndex = i + 1;
            r.sourceFrameFirst = i + 1; r.sourceFrameLast = i + 1; r.averagedFrames = 1;
            r.aggregationVersion = QStringLiteral("v1"); r.relativePath = rel;
            r.pixelFormat = QStringLiteral("UInt16"); r.storageContainer = QStringLiteral("tiff");
            r.width = rawW; r.height = rawH; r.byteLength = tb.size(); r.sha256 = sha256Hex(tb);
            r.appliedCorrections = {true, true, true};
            r.cumulativeAngleDeg = static_cast<double>(i) * 10.0;
            r.txMm = tx ? 130.0 : 0.0;
            r.poseSource = PoseSource::Measured; r.poseTrusted = true;
            r.timeSource = QStringLiteral("HardwareExposureSync");
            w.committed.push_back(r);
            QJsonObject lineObj{
                {QStringLiteral("schemaVersion"), 1}, {QStringLiteral("runId"), r.runId},
                {QStringLiteral("projectionIndex"), r.projectionIndex},
                {QStringLiteral("sourceFrameRange"), QJsonArray{r.sourceFrameFirst, r.sourceFrameLast}},
                {QStringLiteral("averagedFrames"), 1}, {QStringLiteral("aggregationVersion"), r.aggregationVersion},
                {QStringLiteral("relativePath"), r.relativePath}, {QStringLiteral("pixelFormat"), r.pixelFormat},
                {QStringLiteral("storageContainer"), r.storageContainer},
                {QStringLiteral("width"), r.width}, {QStringLiteral("height"), r.height},
                {QStringLiteral("byteLength"), r.byteLength}, {QStringLiteral("sha256"), r.sha256},
                {QStringLiteral("appliedCorrections"), QJsonObject{{QStringLiteral("offsetApplied"), true}, {QStringLiteral("gainApplied"), true}, {QStringLiteral("defectMapApplied"), true}}},
                {QStringLiteral("cumulativeAngleDeg"), r.cumulativeAngleDeg},
                {QStringLiteral("szMm"), 0.0}, {QStringLiteral("dzMm"), 0.0}, {QStringLiteral("txMm"), r.txMm},
                {QStringLiteral("poseSource"), QStringLiteral("Measured")}, {QStringLiteral("poseTrusted"), true},
                {QStringLiteral("timeSource"), r.timeSource}};
            QFile jf(QDir(dir).filePath(QStringLiteral("projections.committed.jsonl")));
            ASSERT_TRUE(jf.open(QIODevice::WriteOnly | QIODevice::Append));
            jf.write(QJsonDocument(lineObj).toJson(QJsonDocument::Compact) + "\n");
        }
        if (writeFinal) w.writeFinalJson(QStringLiteral("Completed"), nViews, true);
    };

    QTemporaryDir workRoot;
    ASSERT_TRUE(workRoot.isValid());
    const QString samePath = workRoot.filePath(QStringLiteral("active_slot"));
    writeArchive(samePath, QStringLiteral("archive-A"), true, fpTx.projections, nViews, true);

    const ReconDatasetInfo infoA = scanReconDataset(samePath);
    ASSERT_TRUE(infoA.valid && infoA.isSessionV1Archive);
    ASSERT_EQ(infoA.sessionV1RunId, QStringLiteral("archive-A"));
    ASSERT_FALSE(infoA.sessionV1Sha256.isEmpty());
    const SessionV1ExpectedIdentity idA{infoA.sessionV1RunId, infoA.sessionV1Sha256};

    // 1) Boundary manual v tests on archive-A (v=23.5 OK, v=47 & v=0 blocked by default, confirmed when allowZeroRay=true)
    ReconGeometry gMan = infoA.detectedGeometry;
    gMan.centerPolicy = ReconCenterPolicy::ManualFixed;
    gMan.uCorPx = 40.25;
    gMan.voxelWidthMm = 0.5; gMan.voxelHeightMm = 0.5;
    ReconExportOptions exp;
    exp.bitDepth = OutputBitDepth::UInt16;
    exp.backend = ReconBackendKind::LeapCpu;

    // 1a) v=23.5 -> all 12 slices covered
    {
        QTemporaryDir out23; ASSERT_TRUE(out23.isValid());
        gMan.vCenterPx = 23.5; exp.outputDir = out23.path(); exp.allowZeroRayUncoveredSlices = false;
        const auto r = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        ASSERT_TRUE(r.batchResult.ok) << r.batchResult.errorText.toStdString();
        EXPECT_EQ(r.batchResult.slicesWritten, 12);
        EXPECT_EQ(r.coverage.uncoveredSliceCount, 0);
        EXPECT_EQ(r.coverage.coveredSliceCount, 12);
    }

    // 1b) v=47.0 -> slices 8..12 zero-ray -> blocked by default (0 TIFFs / 0 metadata), allowed if explicitly confirmed
    {
        QTemporaryDir out47Blk, out47Ok; ASSERT_TRUE(out47Blk.isValid() && out47Ok.isValid());
        gMan.vCenterPx = 47.0; exp.outputDir = out47Blk.path(); exp.allowZeroRayUncoveredSlices = false;
        const auto rBlk = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        EXPECT_FALSE(rBlk.batchResult.ok);
        EXPECT_EQ(rBlk.coverage.uncoveredTopSliceCount, 5);
        EXPECT_EQ(rBlk.coverage.uncoveredSliceCount, 5);
        EXPECT_TRUE(rBlk.batchResult.errorText.contains(QStringLiteral("8..12"))) << rBlk.batchResult.errorText.toStdString();
        EXPECT_TRUE(QDir(out47Blk.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(out47Blk.path()).filePath(QStringLiteral("recon_metadata.json"))));

        // Batch queue also blocks & exposes truthful coverage diagnostics (MUST NOT claim "explicitly allowed" on failure!)
        BatchQueueOptions bOpts;
        bOpts.exportTemplate = exp;
        bOpts.hardwareProfile = HardwareProfile::CpuOnly;
        bOpts.preferredBackend = ReconBackendKind::LeapCpu;
        BatchQueueItem bi;
        bi.inputDir = samePath; bi.outputDir = out47Blk.path();
        bi.useCustomGeometry = true; bi.customGeometry = gMan;
        bi.centerPolicy = ReconCenterPolicy::ManualFixed; bi.autoCor = false; bi.manualCorPx = 40.25;
        bi.autoRoi = false; bi.manualRoi = manualRoi;
        const BatchQueueSummary bSum = runReconBatchQueue({bi}, bOpts);
        EXPECT_EQ(bSum.failedItems, 1);
        EXPECT_EQ(bSum.items[0].uncoveredSliceCount, 5);
        EXPECT_TRUE(bSum.items[0].coverageSummaryText.contains(QStringLiteral("publish rejected")))
            << bSum.items[0].coverageSummaryText.toStdString();
        EXPECT_FALSE(bSum.items[0].coverageSummaryText.contains(QStringLiteral("explicitly allowed")))
            << bSum.items[0].coverageSummaryText.toStdString();
        ASSERT_FALSE(bSum.summaryJsonPath.isEmpty());
        {
            QFile sf(bSum.summaryJsonPath);
            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
            const QJsonObject root = QJsonDocument::fromJson(sf.readAll()).object();
            const QJsonObject itObj = root.value(QStringLiteral("items")).toArray().at(0).toObject();
            EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Failed"));
            EXPECT_EQ(itObj.value(QStringLiteral("uncoveredSliceCount")).toInt(), 5);
            const QString covTxt = itObj.value(QStringLiteral("coverageSummary")).toString();
            EXPECT_TRUE(covTxt.contains(QStringLiteral("publish rejected"))) << covTxt.toStdString();
            EXPECT_FALSE(covTxt.contains(QStringLiteral("explicitly allowed"))) << covTxt.toStdString();
        }

        // Explicitly confirmed -> publishes with full coverage metadata AND truthful "explicitly allowed" batch JSON
        exp.outputDir = out47Ok.path(); exp.allowZeroRayUncoveredSlices = true;
        const auto rOk = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        ASSERT_TRUE(rOk.batchResult.ok) << rOk.batchResult.errorText.toStdString();
        QFile mf(QDir(out47Ok.path()).filePath(QStringLiteral("recon_metadata.json")));
        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
        const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
        EXPECT_EQ(meta.value(QStringLiteral("uncoveredSliceCount")).toInt(), 5);
        EXPECT_EQ(meta.value(QStringLiteral("uncoveredTopSliceCount")).toInt(), 5);
        EXPECT_EQ(meta.value(QStringLiteral("coveredSliceCount")).toInt(), 7);
        EXPECT_LT(meta.value(QStringLiteral("axialRayReachMaxMm")).toDouble(), 0.5);

        QTemporaryDir out47BatchOk; ASSERT_TRUE(out47BatchOk.isValid());
        bOpts.exportTemplate.allowZeroRayUncoveredSlices = true;
        bi.outputDir = out47BatchOk.path();
        const BatchQueueSummary bSumOk = runReconBatchQueue({bi}, bOpts);
        EXPECT_EQ(bSumOk.completedItems, 1);
        ASSERT_FALSE(bSumOk.summaryJsonPath.isEmpty());
        {
            QFile sf(bSumOk.summaryJsonPath);
            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
            const QJsonObject itObj = QJsonDocument::fromJson(sf.readAll()).object().value(QStringLiteral("items")).toArray().at(0).toObject();
            EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Completed"));
            EXPECT_TRUE(itObj.value(QStringLiteral("coverageSummary")).toString().contains(QStringLiteral("explicitly allowed")));
        }
    }

    // 1c) v=0.0 -> slices 1..5 zero-ray -> blocked by default (0 TIFFs / 0 metadata), allowed if explicitly confirmed
    {
        QTemporaryDir out0Blk, out0Ok; ASSERT_TRUE(out0Blk.isValid() && out0Ok.isValid());
        gMan.vCenterPx = 0.0; exp.outputDir = out0Blk.path(); exp.allowZeroRayUncoveredSlices = false;
        const auto rBlk = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        EXPECT_FALSE(rBlk.batchResult.ok);
        EXPECT_EQ(rBlk.coverage.uncoveredBottomSliceCount, 5);
        EXPECT_TRUE(rBlk.batchResult.errorText.contains(QStringLiteral("1..5"))) << rBlk.batchResult.errorText.toStdString();
        EXPECT_TRUE(QDir(out0Blk.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(out0Blk.path()).filePath(QStringLiteral("recon_metadata.json"))));

        exp.outputDir = out0Ok.path(); exp.allowZeroRayUncoveredSlices = true;
        const auto rOk = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        ASSERT_TRUE(rOk.batchResult.ok) << rOk.batchResult.errorText.toStdString();
        QFile mf(QDir(out0Ok.path()).filePath(QStringLiteral("recon_metadata.json")));
        ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
        const QJsonObject meta = QJsonDocument::fromJson(mf.readAll()).object();
        EXPECT_EQ(meta.value(QStringLiteral("uncoveredBottomSliceCount")).toInt(), 5);
        EXPECT_EQ(meta.value(QStringLiteral("coveredSliceCount")).toInt(), 7);
    }

    // 2) Same-path identity check: appending frames to SAME session (same runId & header SHA) succeeds;
    //    replacing with different runId OR same runId with modified header MUST fail with 0 TIFFs / 0 metadata!
    {
        // Append frames to same online session (same runId & header SHA-256)
        const QString livePath = workRoot.filePath(QStringLiteral("live_slot"));
        writeArchive(livePath, QStringLiteral("live-A"), true, fpTx.projections, 10, false);
        const ReconDatasetInfo liveInfo10 = scanReconDataset(livePath);
        ASSERT_TRUE(liveInfo10.valid && liveInfo10.isSessionV1Archive);
        const SessionV1ExpectedIdentity liveId{liveInfo10.sessionV1RunId, liveInfo10.sessionV1Sha256};
        writeArchive(livePath, QStringLiteral("live-A"), true, fpTx.projections, nViews, true);
        EXPECT_TRUE(verifySessionV1IdentityOnDisk(livePath, liveId));

        // Swap samePath -> archive-B (different runId, tau=0)
        writeArchive(samePath, QStringLiteral("archive-B"), false, fpCirc.projections, nViews, true);
        EXPECT_FALSE(verifySessionV1IdentityOnDisk(samePath, idA));
        QTemporaryDir outSwap1; ASSERT_TRUE(outSwap1.isValid());
        gMan.vCenterPx = 23.5; exp.outputDir = outSwap1.path(); exp.allowZeroRayUncoveredSlices = false;
        const auto rSwap1 = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        EXPECT_FALSE(rSwap1.batchResult.ok);
        EXPECT_TRUE(rSwap1.archiveIdentityMismatch);
        EXPECT_TRUE(QDir(outSwap1.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outSwap1.path()).filePath(QStringLiteral("recon_metadata.json"))));

        // Swap samePath -> SAME runId="archive-A" but modified scan_session.json header (tau=0, different SHA-256)
        writeArchive(samePath, QStringLiteral("archive-A"), false, fpCirc.projections, nViews, true);
        EXPECT_FALSE(verifySessionV1IdentityOnDisk(samePath, idA));
        QTemporaryDir outSwap2; ASSERT_TRUE(outSwap2.isValid());
        exp.outputDir = outSwap2.path();
        const auto rSwap2 = exportSessionV1OfficialVolume(samePath, gMan, manualRoi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
        EXPECT_FALSE(rSwap2.batchResult.ok);
        EXPECT_TRUE(rSwap2.archiveIdentityMismatch);
        EXPECT_TRUE(QDir(outSwap2.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outSwap2.path()).filePath(QStringLiteral("recon_metadata.json"))));

        // 3) Batch queue identity enforcement (review 6544493142 Blocker #1):
        //    - Queued archive-A swapped to archive-B (different runId) -> fails with 0 files while sibling succeeds
        //    - Queued archive-A swapped to same runId with modified header -> fails with 0 files
        //    - Queued live-A with frames appended (same runId & header SHA) -> succeeds!
        const QString siblingPath = workRoot.filePath(QStringLiteral("sibling_ok"));
        writeArchive(siblingPath, QStringLiteral("sibling-ok"), false, fpCirc.projections, nViews, true);
        const ReconDatasetInfo sibInfo = scanReconDataset(siblingPath);
        ASSERT_TRUE(sibInfo.valid && sibInfo.isSessionV1Archive);

        BatchQueueOptions qOpts;
        qOpts.exportTemplate.bitDepth = OutputBitDepth::UInt16;
        qOpts.exportTemplate.backend = ReconBackendKind::LeapCpu;
        qOpts.hardwareProfile = HardwareProfile::CpuOnly;
        qOpts.preferredBackend = ReconBackendKind::LeapCpu;

        // 3a) Mixed queue: swapped row (samePath currently holds archive-A modified header) + valid sibling
        QTemporaryDir outQSwapHdr, outQSib;
        ASSERT_TRUE(outQSwapHdr.isValid() && outQSib.isValid());
        BatchQueueItem qSwapped, qSib;
        qSwapped.inputDir = samePath; qSwapped.outputDir = outQSwapHdr.path();
        qSwapped.expectedSessionV1RunId = idA.runId; qSwapped.expectedSessionV1Sha256 = idA.scanSessionSha256;
        qSwapped.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect; qSwapped.autoCor = false;
        qSwapped.autoRoi = false; qSwapped.manualRoi = manualRoi;

        qSib.inputDir = siblingPath; qSib.outputDir = outQSib.path();
        qSib.expectedSessionV1RunId = sibInfo.sessionV1RunId; qSib.expectedSessionV1Sha256 = sibInfo.sessionV1Sha256;
        qSib.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect; qSib.autoCor = false;
        qSib.autoRoi = false; qSib.manualRoi = manualRoi;

        const BatchQueueSummary sumMixed1 = runReconBatchQueue({qSwapped, qSib}, qOpts);
        EXPECT_EQ(sumMixed1.failedItems, 1);
        EXPECT_EQ(sumMixed1.completedItems, 1);
        EXPECT_EQ(sumMixed1.items[0].state, BatchQueueItemState::Failed);
        EXPECT_EQ(sumMixed1.items[0].expectedSessionV1RunId, idA.runId);
        EXPECT_EQ(sumMixed1.items[0].expectedSessionV1Sha256, idA.scanSessionSha256);
        EXPECT_TRUE(QDir(outQSwapHdr.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outQSwapHdr.path()).filePath(QStringLiteral("recon_metadata.json"))));
        EXPECT_EQ(sumMixed1.items[1].state, BatchQueueItemState::Completed);
        EXPECT_EQ(sumMixed1.items[1].slicesWritten, 12);

        // 3b) Different runId swap (archive-B) on queued row -> fails with 0 files
        writeArchive(samePath, QStringLiteral("archive-B"), false, fpCirc.projections, nViews, true);
        QTemporaryDir outQSwapRun; ASSERT_TRUE(outQSwapRun.isValid());
        qSwapped.outputDir = outQSwapRun.path();
        const BatchQueueSummary sumSwapRun = runReconBatchQueue({qSwapped}, qOpts);
        EXPECT_EQ(sumSwapRun.failedItems, 1);
        EXPECT_EQ(sumSwapRun.completedItems, 0);
        EXPECT_TRUE(QDir(outQSwapRun.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outQSwapRun.path()).filePath(QStringLiteral("recon_metadata.json"))));

        // 3c) Live session frame append (same runId & header SHA) -> succeeds!
        QTemporaryDir outQLive; ASSERT_TRUE(outQLive.isValid());
        BatchQueueItem qLive;
        qLive.inputDir = livePath; qLive.outputDir = outQLive.path();
        qLive.expectedSessionV1RunId = liveId.runId; qLive.expectedSessionV1Sha256 = liveId.scanSessionSha256;
        qLive.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect; qLive.autoCor = false;
        qLive.autoRoi = false; qLive.manualRoi = manualRoi;
        const BatchQueueSummary sumLive = runReconBatchQueue({qLive}, qOpts);
        EXPECT_EQ(sumLive.completedItems, 1) << sumLive.items[0].errorText.toStdString();
        EXPECT_EQ(sumLive.items[0].slicesWritten, 12);
        EXPECT_EQ(sumLive.items[0].totalSlices, 12);

        // 3d) Review 6544897851 Medium #2: Re-running a previously COMPLETED row after on-disk archive swap
        //     into a new empty output root MUST clear stale slicesWritten/totalSlices/coverage/backend
        //     in both BatchQueueSummary and batch_recon_summary.json!
        writeArchive(livePath, QStringLiteral("live-B-swapped"), false, fpCirc.projections, nViews, true);
        QTemporaryDir outQLiveRerunRoot; ASSERT_TRUE(outQLiveRerunRoot.isValid());
        auto rerunItems = sumLive.items;
        rerunItems[0].outputDir = QDir(outQLiveRerunRoot.path()).filePath(QStringLiteral("live_slot"));
        BatchQueueOptions rerunOpts = qOpts;
        rerunOpts.outputMode = BatchQueueOutputMode::UnifiedRoot;
        rerunOpts.unifiedOutputRoot = outQLiveRerunRoot.path();
        const BatchQueueSummary sumRerun = runReconBatchQueue(rerunItems, rerunOpts);
        EXPECT_EQ(sumRerun.failedItems, 1);
        EXPECT_EQ(sumRerun.completedItems, 0);
        ASSERT_EQ(sumRerun.items.size(), 1u);
        EXPECT_EQ(sumRerun.items[0].state, BatchQueueItemState::Failed);
        EXPECT_EQ(sumRerun.items[0].slicesWritten, 0);
        EXPECT_EQ(sumRerun.items[0].slicesSkipped, 0);
        EXPECT_EQ(sumRerun.items[0].totalSlices, 0);
        EXPECT_TRUE(sumRerun.items[0].backendUsed.isEmpty());
        EXPECT_TRUE(sumRerun.items[0].volumeDimsText.isEmpty());
        EXPECT_TRUE(sumRerun.items[0].coverageSummaryText.isEmpty());
        EXPECT_TRUE(QDir(rerunItems[0].outputDir).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(rerunItems[0].outputDir).filePath(QStringLiteral("recon_metadata.json"))));
        ASSERT_FALSE(sumRerun.summaryJsonPath.isEmpty());
        {
            QFile sf(sumRerun.summaryJsonPath);
            ASSERT_TRUE(sf.open(QIODevice::ReadOnly));
            const QJsonObject root = QJsonDocument::fromJson(sf.readAll()).object();
            EXPECT_EQ(root.value(QStringLiteral("failedItems")).toInt(), 1);
            EXPECT_EQ(root.value(QStringLiteral("completedItems")).toInt(), 0);
            const QJsonObject itObj = root.value(QStringLiteral("items")).toArray().at(0).toObject();
            EXPECT_EQ(itObj.value(QStringLiteral("state")).toString(), QStringLiteral("Failed"));
            EXPECT_EQ(itObj.value(QStringLiteral("slicesWritten")).toInt(), 0);
            EXPECT_EQ(itObj.value(QStringLiteral("slicesSkipped")).toInt(), 0);
            EXPECT_EQ(itObj.value(QStringLiteral("totalSlices")).toInt(), 0);
            EXPECT_TRUE(itObj.value(QStringLiteral("backendUsed")).toString().isEmpty());
            EXPECT_TRUE(itObj.value(QStringLiteral("coverageSummary")).toString().isEmpty());
        }

        // 3e) Review 6545697511: Shared BatchQueueItem::clearRunOutputs() preserves identity/recipe/outputDir
        //     while clearing all per-run outputs; AND v1-bound row replaced on disk with plain TIFF + geometry.json
        //     (non-v1) MUST fail batch execution cleanly with 0 files and 0 slicesWritten!
        {
            BatchQueueItem chk = sumLive.items[0];
            chk.backendUsed = QStringLiteral("LeapCpu");
            chk.volumeDimsText = QStringLiteral("40x40x6");
            chk.coverageSummaryText = QStringLiteral("covered");
            chk.uncoveredSliceCount = 3;
            chk.axialRayReachMinMm = -2.0;
            chk.axialRayReachMaxMm = 2.0;
            chk.clearRunOutputs();
            EXPECT_EQ(chk.expectedSessionV1RunId, liveId.runId);
            EXPECT_EQ(chk.expectedSessionV1Sha256, liveId.scanSessionSha256);
            EXPECT_EQ(chk.outputDir, sumLive.items[0].outputDir);
            EXPECT_EQ(chk.slicesWritten, 0);
            EXPECT_EQ(chk.slicesSkipped, 0);
            EXPECT_EQ(chk.totalSlices, 0);
            EXPECT_TRUE(chk.backendUsed.isEmpty());
            EXPECT_TRUE(chk.volumeDimsText.isEmpty());
            EXPECT_TRUE(chk.coverageSummaryText.isEmpty());
            EXPECT_EQ(chk.uncoveredSliceCount, 0);

            const QString plainTiffSlot = workRoot.filePath(QStringLiteral("v1_replaced_by_plain_tiff"));
            QDir().mkpath(QDir(plainTiffSlot).filePath(QStringLiteral("Projections")));
            const QJsonObject gJson{
                {QStringLiteral("modality"), QStringLiteral("ConeBeam")},
                {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
                {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
                {QStringLiteral("voxelWidthMm"), 0.5}, {QStringLiteral("voxelHeightMm"), 0.5},
                {QStringLiteral("detCols"), rawW}, {QStringLiteral("detRows"), rawH},
                {QStringLiteral("totalFrames"), nViews}, {QStringLiteral("startAngleDeg"), 0.0},
                {QStringLiteral("angularSpanDeg"), 360.0}, {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                {QStringLiteral("verticalFlip"), false}, {QStringLiteral("uCorPx"), 39.5}, {QStringLiteral("vCenterPx"), 23.5}};
            {
                QFile gf(QDir(plainTiffSlot).filePath(QStringLiteral("geometry.json")));
                ASSERT_TRUE(gf.open(QIODevice::WriteOnly));
                gf.write(QJsonDocument(gJson).toJson(QJsonDocument::Indented));
            }
            const std::size_t frameN = static_cast<std::size_t>(rawH) * rawW;
            for (int i = 0; i < nViews; ++i) {
                std::vector<float> scaled(frameN, 0.0f);
                for (std::size_t k = 0; k < frameN; ++k) {
                    scaled[k] = static_cast<float>(std::clamp(
                        i0Val * std::exp(-static_cast<double>(fpCirc.projections[static_cast<std::size_t>(i) * frameN + k])),
                        1.0, 65535.0));
                }
                ASSERT_TRUE(helical::saveSliceTiffUInt16(
                    QDir(plainTiffSlot).filePath(QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'))),
                    scaled.data(), rawW, rawH, 1.0, 0.0f, 65535.0f));
            }
            QTemporaryDir outPlainSwap; ASSERT_TRUE(outPlainSwap.isValid());
            BatchQueueItem qV1ToPlain = sumLive.items[0];
            qV1ToPlain.inputDir = plainTiffSlot;
            qV1ToPlain.outputDir = outPlainSwap.path();
            const BatchQueueSummary sumV1ToPlain = runReconBatchQueue({qV1ToPlain}, qOpts);
            EXPECT_EQ(sumV1ToPlain.failedItems, 1);
            EXPECT_EQ(sumV1ToPlain.completedItems, 0);
            EXPECT_EQ(sumV1ToPlain.items[0].slicesWritten, 0);
            EXPECT_EQ(sumV1ToPlain.items[0].totalSlices, 0);
            EXPECT_TRUE(QDir(outPlainSwap.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
            EXPECT_FALSE(QFileInfo::exists(QDir(outPlainSwap.path()).filePath(QStringLiteral("recon_metadata.json"))));

            // 3f) Review 6546607978 Blocker: ConfirmedNonV1 row replaced on disk by Complete v1, Aborted v1,
            //     or Malformed scan_session.json (both at root and parent of Projections/) MUST be rejected
            //     with 0 files & 0 slicesWritten, AND exportSessionV1OfficialVolume MUST set archiveIdentityMismatch
            //     when scan_session.json disappears!
            BatchQueueItem qNonV1;
            qNonV1.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
            qNonV1.centerPolicy = ReconCenterPolicy::ManualFixed;
            qNonV1.autoCor = false; qNonV1.manualCorPx = 39.5;
            qNonV1.autoRoi = false; qNonV1.manualRoi = manualRoi;

            // Plain TIFF (confirmed non-v1) -> Complete v1 at root AND at parent of Projections/
            QTemporaryDir outNonV1ToV1Root, outNonV1ToV1Sub, outNonV1ToMal;
            ASSERT_TRUE(outNonV1ToV1Root.isValid() && outNonV1ToV1Sub.isValid() && outNonV1ToMal.isValid());
            qNonV1.inputDir = siblingPath; qNonV1.outputDir = outNonV1ToV1Root.path();
            const BatchQueueSummary sumNV1Root = runReconBatchQueue({qNonV1}, qOpts);
            EXPECT_EQ(sumNV1Root.failedItems, 1);
            EXPECT_EQ(sumNV1Root.items[0].slicesWritten, 0);
            EXPECT_TRUE(QDir(outNonV1ToV1Root.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());

            qNonV1.inputDir = QDir(siblingPath).filePath(QStringLiteral("Projections"));
            qNonV1.outputDir = outNonV1ToV1Sub.path();
            const BatchQueueSummary sumNV1Sub = runReconBatchQueue({qNonV1}, qOpts);
            EXPECT_EQ(sumNV1Sub.failedItems, 1);
            EXPECT_EQ(sumNV1Sub.items[0].slicesWritten, 0);
            EXPECT_TRUE(QDir(outNonV1ToV1Sub.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());

            // Plain TIFF -> Malformed scan_session.json
            {
                QFile mf(QDir(plainTiffSlot).filePath(QStringLiteral("scan_session.json")));
                ASSERT_TRUE(mf.open(QIODevice::WriteOnly));
                mf.write("{");
            }
            qNonV1.inputDir = plainTiffSlot; qNonV1.outputDir = outNonV1ToMal.path();
            const BatchQueueSummary sumNV1Mal = runReconBatchQueue({qNonV1}, qOpts);
            EXPECT_EQ(sumNV1Mal.failedItems, 1);
            EXPECT_EQ(sumNV1Mal.items[0].slicesWritten, 0);
            EXPECT_TRUE(QDir(outNonV1ToMal.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty());
            QFile::remove(QDir(plainTiffSlot).filePath(QStringLiteral("scan_session.json")));

            // Missing scan_session.json when expectedIdentity is set MUST set archiveIdentityMismatch=true!
            QTemporaryDir outMissingV1; ASSERT_TRUE(outMissingV1.isValid());
            ReconExportOptions expMiss = exp;
            expMiss.outputDir = outMissingV1.path();
            const auto missRes = exportSessionV1OfficialVolume(
                plainTiffSlot, gMan, manualRoi, expMiss, HardwareProfile::CpuOnly, nullptr, nullptr, idA);
            EXPECT_FALSE(missRes.batchResult.ok);
            EXPECT_TRUE(missRes.archiveIdentityMismatch);

            // 3g) Review 6547418046 Blocker: Deterministic mid-run TOCTOU matrix on ConfirmedNonV1 row!
            //     Inject Complete TX v1 / Aborted TX v1 / Malformed scan_session.json at 3 exact points:
            //       (0) Inside center-slice previewCb (after 40x40 preview finishes),
            //       (1) On first itemUpdatedCb(state == Reconstructing),
            //       (2) Mid-slab inside progressCb (after slab 1/2 finishes with overrideSlabNz=3).
            //     In ALL 9 cases: failed row MUST be rejected with 0 TIFFs, 0 recon_metadata.json,
            //     slicesWritten=0, totalSlices=0, while valid sibling row 1 MUST complete cleanly!
            auto writePlainTiffCase = [&](const QString &dstDir) {
                QDir(dstDir).removeRecursively();
                QDir().mkpath(QDir(dstDir).filePath(QStringLiteral("Projections")));
                QFile gf(QDir(dstDir).filePath(QStringLiteral("geometry.json")));
                ASSERT_TRUE(gf.open(QIODevice::WriteOnly));
                gf.write(QJsonDocument(gJson).toJson(QJsonDocument::Indented));
                for (int i = 0; i < nViews; ++i) {
                    std::vector<float> scaled(frameN, 0.0f);
                    for (std::size_t k = 0; k < frameN; ++k) {
                        scaled[k] = static_cast<float>(std::clamp(
                            i0Val * std::exp(-static_cast<double>(fpCirc.projections[static_cast<std::size_t>(i) * frameN + k])),
                            1.0, 65535.0));
                    }
                    ASSERT_TRUE(helical::saveSliceTiffUInt16(
                        QDir(dstDir).filePath(QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'))),
                        scaled.data(), rawW, rawH, 1.0, 0.0f, 65535.0f));
                }
            };
            auto injectSwapPayload = [&](const QString &dstDir, int payloadKind) {
                if (payloadKind == 0) {
                    // Complete TX v1 archive (all projections replaced + scan_session.json + Completed session_final.json)
                    writeArchive(dstDir, QStringLiteral("toctou_complete_v1"), true, fpTx.projections, nViews, true);
                } else if (payloadKind == 1) {
                    // Aborted TX v1 archive (all projections replaced + scan_session.json + Aborted session_final.json)
                    writeArchive(dstDir, QStringLiteral("toctou_aborted_v1"), true, fpTx.projections, nViews, true);
                    QFile ff(QDir(dstDir).filePath(QStringLiteral("session_final.json")));
                    ASSERT_TRUE(ff.open(QIODevice::ReadOnly));
                    QJsonObject finObj = QJsonDocument::fromJson(ff.readAll()).object();
                    ff.close();
                    finObj.insert(QStringLiteral("status"), QStringLiteral("Aborted"));
                    finObj.insert(QStringLiteral("publishable"), false);
                    ASSERT_TRUE(ff.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    ff.write(QJsonDocument(finObj).toJson(QJsonDocument::Indented));
                } else {
                    // Malformed scan_session.json appearing on disk
                    QFile mf(QDir(dstDir).filePath(QStringLiteral("scan_session.json")));
                    ASSERT_TRUE(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
                    mf.write("{");
                }
            };

            ReconGeometry gPlainMan = scanReconDataset(plainTiffSlot).detectedGeometry;
            gPlainMan.centerPolicy = ReconCenterPolicy::ManualFixed;
            gPlainMan.uCorPx = 40.25; gPlainMan.vCenterPx = 20.25;
            gPlainMan.voxelWidthMm = 1.0; gPlainMan.voxelHeightMm = 1.0; // 40x40x6

            for (int hookPoint = 0; hookPoint < 3; ++hookPoint) {
                for (int payloadKind = 0; payloadKind < 3; ++payloadKind) {
                    const QString caseSlot = workRoot.filePath(
                        QStringLiteral("toctou_slot_h%1_p%2").arg(hookPoint).arg(payloadKind));
                    writePlainTiffCase(caseSlot);

                    QTemporaryDir outCase0, outCase1;
                    ASSERT_TRUE(outCase0.isValid() && outCase1.isValid());
                    BatchQueueItem it0;
                    it0.inputDir = caseSlot; it0.displayName = QStringLiteral("toctou_plain");
                    it0.outputDir = outCase0.path();
                    it0.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                    it0.useCustomGeometry = true; it0.customGeometry = gPlainMan;
                    it0.centerPolicy = ReconCenterPolicy::ManualFixed;
                    it0.autoCor = false; it0.manualCorPx = 40.25;
                    it0.autoRoi = false; it0.manualRoi = manualRoi;

                    BatchQueueItem it1 = qSib;
                    it1.outputDir = outCase1.path();

                    BatchQueueOptions tOpts = qOpts;
                    if (hookPoint == 2) {
                        tOpts.hardwareOverrides.overrideSlabNz = true;
                        tOpts.hardwareOverrides.slabNz = 3; // 6 slices -> 2 slabs!
                    }
                    bool injected = false;
                    auto itemCb = [&](int idx, const BatchQueueItem &cur) {
                        if (hookPoint == 1 && !injected && idx == 0 && cur.state == BatchQueueItemState::Reconstructing) {
                            injected = true;
                            injectSwapPayload(caseSlot, payloadKind);
                        }
                    };
                    auto progCb = [&](const BatchQueueProgress &bp) {
                        if (hookPoint == 2 && !injected && bp.currentIndex == 0 &&
                            bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                            injected = true;
                            injectSwapPayload(caseSlot, payloadKind);
                        }
                    };
                    auto prevCb = [&](int idx, const ReconSliceResult &sl, const OrthogonalScoutResult &, const ReconRoiBox &, double) {
                        if (hookPoint == 0 && !injected && idx == 0 && sl.ok) {
                            EXPECT_EQ(sl.width, 40);
                            EXPECT_EQ(sl.height, 40);
                            injected = true;
                            injectSwapPayload(caseSlot, payloadKind);
                        }
                    };

                    const BatchQueueSummary tSum = runReconBatchQueue({it0, it1}, tOpts, nullptr, itemCb, progCb, prevCb);
                    const std::string tag = QStringLiteral("hook=%1 payload=%2").arg(hookPoint).arg(payloadKind).toStdString();
                    EXPECT_TRUE(injected) << tag;
                    EXPECT_EQ(tSum.failedItems, 1) << tag;
                    EXPECT_EQ(tSum.completedItems, 1) << tag;
                    ASSERT_EQ(tSum.items.size(), 2u) << tag;
                    EXPECT_EQ(tSum.items[0].state, BatchQueueItemState::Failed) << tag;
                    EXPECT_EQ(tSum.items[0].slicesWritten, 0) << tag;
                    EXPECT_EQ(tSum.items[0].slicesSkipped, 0) << tag;
                    EXPECT_EQ(tSum.items[0].totalSlices, 0) << tag;
                    EXPECT_TRUE(QDir(outCase0.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty()) << tag;
                    EXPECT_FALSE(QFileInfo::exists(QDir(outCase0.path()).filePath(QStringLiteral("recon_metadata.json")))) << tag;
                    // Valid sibling row 1 MUST still complete cleanly!
                    EXPECT_EQ(tSum.items[1].state, BatchQueueItemState::Completed) << tag;
                    EXPECT_EQ(tSum.items[1].slicesWritten, 12) << tag;
                    EXPECT_TRUE(QFileInfo::exists(QDir(outCase1.path()).filePath(QStringLiteral("recon_metadata.json")))) << tag;
                }
            }

            // 3h) Review 6548232081 Blocker: Isolated staging & exact owned-file resume rollback!
            //     Verify mid-slab swap to Aborted TX v1 across 4 isolation scenarios:
            //       (1) Empty output dir + concurrent unrelated-DR.tiff copied mid-run -> DR preserved byte-for-byte, 0 failed slices/meta, 0 leftover stage dirs;
            //       (2) Pre-existing unrelated-DR.tiff before start -> DR preserved byte-for-byte, 0 failed slices/meta, 0 leftover stage dirs;
            //       (3) Clean empty output dir without DR -> 0 failed slices/meta, 0 leftover stage dirs;
            //       (4) Existing valid resumable output (slices 0..1 + recon_metadata.json) + pre-existing & concurrent DR
            //           -> prior valid slices 0..1 & recon_metadata.json & both DRs preserved byte-for-byte,
            //              failed new slices 2..5 removed, sibling row completes, AND preserved output later resumes cleanly!
            auto readBytes = [](const QString &p) -> QByteArray {
                QFile f(p);
                return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
            };
            const QByteArray drMagicBytes("CTSTUDIO-UNRELATED-DR-TIFF-SENTINEL-20261229");
            const QByteArray drConcurrentBytes("CTSTUDIO-CONCURRENT-DR-TIFF-SENTINEL-20261229");

            for (int isoCase = 0; isoCase < 3; ++isoCase) {
                const QString caseSlot = workRoot.filePath(QStringLiteral("toctou_iso_%1").arg(isoCase));
                writePlainTiffCase(caseSlot);
                QTemporaryDir outIso0, outIso1;
                ASSERT_TRUE(outIso0.isValid() && outIso1.isValid());
                const QString drPath = QDir(outIso0.path()).filePath(QStringLiteral("unrelated-DR.tiff"));
                if (isoCase == 1) {
                    QFile df(drPath);
                    ASSERT_TRUE(df.open(QIODevice::WriteOnly));
                    ASSERT_EQ(df.write(drMagicBytes), drMagicBytes.size());
                }

                BatchQueueItem it0;
                it0.inputDir = caseSlot; it0.displayName = QStringLiteral("iso_plain");
                it0.outputDir = outIso0.path();
                it0.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                it0.useCustomGeometry = true; it0.customGeometry = gPlainMan;
                it0.centerPolicy = ReconCenterPolicy::ManualFixed;
                it0.autoCor = false; it0.manualCorPx = 40.25;
                it0.autoRoi = false; it0.manualRoi = manualRoi;
                BatchQueueItem it1 = qSib;
                it1.outputDir = outIso1.path();

                BatchQueueOptions isoOpts = qOpts;
                isoOpts.hardwareOverrides.overrideSlabNz = true;
                isoOpts.hardwareOverrides.slabNz = 3; // 6 slices -> 2 slabs
                bool injected = false;
                auto progCb = [&](const BatchQueueProgress &bp) {
                    if (!injected && bp.currentIndex == 0 &&
                        bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                        if (isoCase == 0) {
                            QFile df(drPath);
                            ASSERT_TRUE(df.open(QIODevice::WriteOnly));
                            ASSERT_EQ(df.write(drMagicBytes), drMagicBytes.size());
                            ASSERT_TRUE(QFileInfo::exists(drPath));
                        }
                        injected = true;
                        injectSwapPayload(caseSlot, /*Aborted TX v1*/ 1);
                    }
                };
                const BatchQueueSummary isoSum = runReconBatchQueue({it0, it1}, isoOpts, nullptr, nullptr, progCb, nullptr);
                const std::string tag = QStringLiteral("isoCase=%1").arg(isoCase).toStdString();
                EXPECT_TRUE(injected) << tag;
                EXPECT_EQ(isoSum.failedItems, 1) << tag;
                EXPECT_EQ(isoSum.completedItems, 1) << tag;
                EXPECT_EQ(isoSum.items[0].state, BatchQueueItemState::Failed) << tag;
                EXPECT_EQ(isoSum.items[0].slicesWritten, 0) << tag;
                EXPECT_EQ(isoSum.items[0].totalSlices, 0) << tag;
                EXPECT_TRUE(QDir(outIso0.path()).entryList({QStringLiteral("slice_*.tif*")}, QDir::Files).isEmpty()) << tag;
                EXPECT_FALSE(QFileInfo::exists(QDir(outIso0.path()).filePath(QStringLiteral("recon_metadata.json")))) << tag;
                EXPECT_TRUE(QDir(outIso0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty()) << tag;
                if (isoCase == 0 || isoCase == 1) {
                    EXPECT_TRUE(QFileInfo::exists(drPath)) << tag;
                    EXPECT_EQ(readBytes(drPath), drMagicBytes) << tag;
                } else {
                    EXPECT_TRUE(QDir(outIso0.path()).entryList({QStringLiteral("*.tif"), QStringLiteral("*.tiff")}, QDir::Files).isEmpty()) << tag;
                }
                EXPECT_EQ(isoSum.items[1].state, BatchQueueItemState::Completed) << tag;
                EXPECT_EQ(isoSum.items[1].slicesWritten, 12) << tag;
            }

            // (4) Existing valid resumable output (slices 0..1 + recon_metadata.json) + pre-existing & concurrent DRs
            {
                const QString resSlot = workRoot.filePath(QStringLiteral("toctou_resume_slot"));
                writePlainTiffCase(resSlot);
                QTemporaryDir outRes0, outRes1;
                ASSERT_TRUE(outRes0.isValid() && outRes1.isValid());

                BatchQueueItem itRes;
                itRes.inputDir = resSlot; itRes.displayName = QStringLiteral("res_plain");
                itRes.outputDir = outRes0.path();
                itRes.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                itRes.useCustomGeometry = true; itRes.customGeometry = gPlainMan;
                itRes.centerPolicy = ReconCenterPolicy::ManualFixed;
                itRes.autoCor = false; itRes.manualCorPx = 40.25;
                itRes.autoRoi = false; itRes.manualRoi = manualRoi;

                // Step 4a: Produce genuine resumable partial output [0..1] (slab 1/3) by canceling cleanly after slab 1
                BatchQueueOptions resOpts = qOpts;
                resOpts.exportTemplate.skipExistingSlabs = true;
                resOpts.exportTemplate.writeMetadataJson = true;
                resOpts.hardwareOverrides.overrideSlabNz = true;
                resOpts.hardwareOverrides.slabNz = 2; // 6 slices -> 3 slabs of 2 slices each
                std::atomic<bool> cancelAfterSlab1{false};
                auto cancelProg = [&](const BatchQueueProgress &bp) {
                    if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                        cancelAfterSlab1.store(true);
                    }
                };
                const BatchQueueSummary partialSum = runReconBatchQueue({itRes}, resOpts, &cancelAfterSlab1, nullptr, cancelProg, nullptr);
                ASSERT_TRUE(partialSum.canceled);
                const QString sl0Path = QDir(outRes0.path()).filePath(QStringLiteral("slice_00000.tiff"));
                const QString sl1Path = QDir(outRes0.path()).filePath(QStringLiteral("slice_00001.tiff"));
                const QString metaPath = QDir(outRes0.path()).filePath(QStringLiteral("recon_metadata.json"));
                ASSERT_TRUE(QFileInfo::exists(sl0Path));
                ASSERT_TRUE(QFileInfo::exists(sl1Path));
                ASSERT_TRUE(QFileInfo::exists(metaPath));
                const QByteArray origSl0 = readBytes(sl0Path);
                const QByteArray origSl1 = readBytes(sl1Path);
                const QByteArray origMeta = readBytes(metaPath);
                ASSERT_FALSE(origSl0.isEmpty() || origSl1.isEmpty() || origMeta.isEmpty());

                // Add pre-existing unrelated DR before resume
                const QString drPrePath = QDir(outRes0.path()).filePath(QStringLiteral("unrelated-DR.tiff"));
                const QString drConcPath = QDir(outRes0.path()).filePath(QStringLiteral("concurrent-DR.tiff"));
                {
                    QFile df(drPrePath);
                    ASSERT_TRUE(df.open(QIODevice::WriteOnly));
                    ASSERT_EQ(df.write(drMagicBytes), drMagicBytes.size());
                }

                // Step 4b: Resume in 2-row queue; after slab 2/3 completes (slices 2..3 written!), add concurrent DR & swap input to Aborted TX v1
                BatchQueueItem itSibRes = qSib;
                itSibRes.outputDir = outRes1.path();
                bool swappedOnSlab2 = false;
                auto resumeSwapProg = [&](const BatchQueueProgress &bp) {
                    if (!swappedOnSlab2 && bp.currentIndex == 0 &&
                        bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                        QFile cf(drConcPath);
                        ASSERT_TRUE(cf.open(QIODevice::WriteOnly));
                        ASSERT_EQ(cf.write(drConcurrentBytes), drConcurrentBytes.size());
                        swappedOnSlab2 = true;
                        injectSwapPayload(resSlot, /*Aborted TX v1*/ 1);
                    }
                };
                const BatchQueueSummary resFailSum = runReconBatchQueue({itRes, itSibRes}, resOpts, nullptr, nullptr, resumeSwapProg, nullptr);
                EXPECT_TRUE(swappedOnSlab2);
                EXPECT_EQ(resFailSum.failedItems, 1);
                EXPECT_EQ(resFailSum.completedItems, 1);
                EXPECT_EQ(resFailSum.items[0].state, BatchQueueItemState::Failed);
                EXPECT_EQ(resFailSum.items[0].slicesWritten, 0);
                EXPECT_EQ(resFailSum.items[0].totalSlices, 0);
                // Prior valid resumable slices 0..1, recon_metadata.json, AND both unrelated DRs MUST be byte-for-byte intact!
                EXPECT_EQ(readBytes(sl0Path), origSl0);
                EXPECT_EQ(readBytes(sl1Path), origSl1);
                EXPECT_EQ(readBytes(metaPath), origMeta);
                EXPECT_EQ(readBytes(drPrePath), drMagicBytes);
                EXPECT_EQ(readBytes(drConcPath), drConcurrentBytes);
                // Failed newly written slices 2..5 MUST NOT remain in official output!
                for (int k = 2; k < 6; ++k) {
                    EXPECT_FALSE(QFileInfo::exists(
                        QDir(outRes0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))))
                        << "slice " << k;
                }
                // Sibling row completed cleanly!
                EXPECT_EQ(resFailSum.items[1].state, BatchQueueItemState::Completed);
                EXPECT_EQ(resFailSum.items[1].slicesWritten, 12);

                // Step 4c: Restore original plain TIFF input and verify preserved partial output [0..1] STILL resumes cleanly!
                writePlainTiffCase(resSlot);
                const BatchQueueSummary resOkSum = runReconBatchQueue({itRes}, resOpts);
                EXPECT_EQ(resOkSum.completedItems, 1) << resOkSum.items[0].errorText.toStdString();
                EXPECT_EQ(resOkSum.items[0].slicesSkipped, 2);
                EXPECT_EQ(resOkSum.items[0].slicesWritten, 4);
                EXPECT_EQ(resOkSum.items[0].totalSlices, 6);
                EXPECT_EQ(readBytes(drPrePath), drMagicBytes);
                EXPECT_EQ(readBytes(drConcPath), drConcurrentBytes);
            }

            // 3i) Review 6549020382 Blocker #1: Reversible transactional overwrite publish under Win32 viewer lock!
            //     Lock first (slice_00000), middle (slice_00003), last (slice_00005), and recon_metadata.json
            //     one by one via CreateFileW(GENERIC_READ, FILE_SHARE_READ, OPEN_EXISTING).
            //     Overwrite publish MUST fail cleanly AND restore ALL 6 prior slices + recon_metadata.json
            //     byte-for-byte! After unlocking, both resume (skip 6) and overwrite (write 6) MUST succeed.
#ifdef Q_OS_WIN
            {
                const QString txSlot = workRoot.filePath(QStringLiteral("tx_publish_lock_slot"));
                writePlainTiffCase(txSlot);
                QTemporaryDir outTx;
                ASSERT_TRUE(outTx.isValid());

                BatchQueueItem itTx;
                itTx.inputDir = txSlot; itTx.displayName = QStringLiteral("tx_lock_plain");
                itTx.outputDir = outTx.path();
                itTx.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                itTx.useCustomGeometry = true; itTx.customGeometry = gPlainMan;
                itTx.centerPolicy = ReconCenterPolicy::ManualFixed;
                itTx.autoCor = false; itTx.manualCorPx = 40.25;
                itTx.autoRoi = false; itTx.manualRoi = manualRoi;

                BatchQueueOptions ovOpts = qOpts;
                ovOpts.exportTemplate.skipExistingSlabs = false;
                ovOpts.exportTemplate.writeMetadataJson = true;
                ovOpts.hardwareOverrides.overrideSlabNz = true;
                ovOpts.hardwareOverrides.slabNz = 2;

                const BatchQueueSummary initSum = runReconBatchQueue({itTx}, ovOpts);
                ASSERT_EQ(initSum.completedItems, 1) << initSum.items[0].errorText.toStdString();
                ASSERT_EQ(initSum.items[0].slicesWritten, 6);

                std::vector<QByteArray> origSlices(6);
                for (int k = 0; k < 6; ++k) {
                    origSlices[static_cast<std::size_t>(k)] = readBytes(
                        QDir(outTx.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
                    ASSERT_FALSE(origSlices[static_cast<std::size_t>(k)].isEmpty());
                }
                const QString metaP = QDir(outTx.path()).filePath(QStringLiteral("recon_metadata.json"));
                const QByteArray origMetaBytes = readBytes(metaP);
                ASSERT_FALSE(origMetaBytes.isEmpty());

                const QStringList lockTargets{
                    QStringLiteral("slice_00000.tiff"),
                    QStringLiteral("slice_00003.tiff"),
                    QStringLiteral("slice_00005.tiff"),
                    QStringLiteral("recon_metadata.json")};
                for (const QString &targetName : lockTargets) {
                    const QString fullP = QDir(outTx.path()).filePath(targetName);
                    const std::wstring wFull = QDir::toNativeSeparators(fullP).toStdWString();
                    HANDLE hLock = ::CreateFileW(wFull.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
                    ASSERT_NE(hLock, INVALID_HANDLE_VALUE) << targetName.toStdString();
                    const BatchQueueSummary failOv = runReconBatchQueue({itTx}, ovOpts);
                    ::CloseHandle(hLock);

                    EXPECT_EQ(failOv.failedItems, 1) << targetName.toStdString();
                    EXPECT_EQ(failOv.completedItems, 0) << targetName.toStdString();
                    EXPECT_EQ(failOv.items[0].state, BatchQueueItemState::Failed) << targetName.toStdString();
                    EXPECT_TRUE(QDir(outTx.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty())
                        << targetName.toStdString();
                    for (int k = 0; k < 6; ++k) {
                        EXPECT_EQ(readBytes(QDir(outTx.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                                  origSlices[static_cast<std::size_t>(k)])
                            << "target=" << targetName.toStdString() << " slice=" << k;
                    }
                    EXPECT_EQ(readBytes(metaP), origMetaBytes) << targetName.toStdString();
                }

                // After unlocking: resume (skip 6) AND overwrite (write 6) MUST both succeed!
                BatchQueueOptions resAfterOpts = ovOpts;
                resAfterOpts.exportTemplate.skipExistingSlabs = true;
                const BatchQueueSummary resAfter = runReconBatchQueue({itTx}, resAfterOpts);
                EXPECT_EQ(resAfter.completedItems, 1) << resAfter.items[0].errorText.toStdString();
                EXPECT_EQ(resAfter.items[0].slicesSkipped, 6);
                EXPECT_EQ(resAfter.items[0].slicesWritten, 0);

                const BatchQueueSummary ovAfter = runReconBatchQueue({itTx}, ovOpts);
                EXPECT_EQ(ovAfter.completedItems, 1) << ovAfter.items[0].errorText.toStdString();
                EXPECT_EQ(ovAfter.items[0].slicesWritten, 6);
            }
#endif

            // 3j) Review 6549020382 High #2: Same-name concurrent file protection (slice_00005.tiff) +
            //     non-same-name control (unrelated-DR.tiff) + same-directory QLockFile mutual exclusion!
            {
                const QByteArray sameNameDrBytes("CTSTUDIO-SAME-NAME-SLICE-00005-EXTERNAL-DR-20261229");
                // (2a) Resume mode with existing [0..1]: during slab 2 callback, drop external DR named
                //      slice_00005.tiff AND unrelated-DR.tiff, then swap input to Aborted TX v1 ->
                //      failed new slices [2..3] removed, [0..1] + orig metadata + BOTH slice_00005.tiff & unrelated-DR.tiff preserved!
                const QString snSlot = workRoot.filePath(QStringLiteral("same_name_resume_slot"));
                writePlainTiffCase(snSlot);
                QTemporaryDir outSn;
                ASSERT_TRUE(outSn.isValid());
                BatchQueueItem itSn;
                itSn.inputDir = snSlot; itSn.displayName = QStringLiteral("sn_plain");
                itSn.outputDir = outSn.path();
                itSn.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                itSn.useCustomGeometry = true; itSn.customGeometry = gPlainMan;
                itSn.centerPolicy = ReconCenterPolicy::ManualFixed;
                itSn.autoCor = false; itSn.manualCorPx = 40.25;
                itSn.autoRoi = false; itSn.manualRoi = manualRoi;

                BatchQueueOptions snOpts = qOpts;
                snOpts.exportTemplate.skipExistingSlabs = true;
                snOpts.exportTemplate.writeMetadataJson = true;
                snOpts.hardwareOverrides.overrideSlabNz = true;
                snOpts.hardwareOverrides.slabNz = 2;

                std::atomic<bool> cancelS1{false};
                auto cancelS1Cb = [&](const BatchQueueProgress &bp) {
                    if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                        cancelS1.store(true);
                    }
                };
                ASSERT_TRUE(runReconBatchQueue({itSn}, snOpts, &cancelS1, nullptr, cancelS1Cb, nullptr).canceled);
                const QByteArray snOrig0 = readBytes(QDir(outSn.path()).filePath(QStringLiteral("slice_00000.tiff")));
                const QByteArray snOrig1 = readBytes(QDir(outSn.path()).filePath(QStringLiteral("slice_00001.tiff")));
                const QByteArray snOrigMeta = readBytes(QDir(outSn.path()).filePath(QStringLiteral("recon_metadata.json")));
                const QString sn00005Path = QDir(outSn.path()).filePath(QStringLiteral("slice_00005.tiff"));
                const QString snUnrelPath = QDir(outSn.path()).filePath(QStringLiteral("unrelated-DR.tiff"));

                bool droppedOnS2 = false;
                auto dropAndSwapCb = [&](const BatchQueueProgress &bp) {
                    if (!droppedOnS2 && bp.itemState == BatchQueueItemState::Reconstructing &&
                        bp.itemProgress.completedSlabs >= 2) {
                        writeBytesChecked(sn00005Path, sameNameDrBytes);
                        writeBytesChecked(snUnrelPath, drMagicBytes);
                        droppedOnS2 = true;
                        injectSwapPayload(snSlot, /*Aborted TX v1*/ 1);
                    }
                };
                const BatchQueueSummary snFail = runReconBatchQueue({itSn}, snOpts, nullptr, nullptr, dropAndSwapCb, nullptr);
                EXPECT_TRUE(droppedOnS2);
                EXPECT_EQ(snFail.failedItems, 1);
                EXPECT_EQ(readBytes(QDir(outSn.path()).filePath(QStringLiteral("slice_00000.tiff"))), snOrig0);
                EXPECT_EQ(readBytes(QDir(outSn.path()).filePath(QStringLiteral("slice_00001.tiff"))), snOrig1);
                EXPECT_EQ(readBytes(QDir(outSn.path()).filePath(QStringLiteral("recon_metadata.json"))), snOrigMeta);
                EXPECT_FALSE(QFileInfo::exists(QDir(outSn.path()).filePath(QStringLiteral("slice_00002.tiff"))));
                EXPECT_FALSE(QFileInfo::exists(QDir(outSn.path()).filePath(QStringLiteral("slice_00003.tiff"))));
                EXPECT_EQ(readBytes(sn00005Path), sameNameDrBytes) << "External same-name DR slice_00005.tiff must NOT be deleted";
                EXPECT_EQ(readBytes(snUnrelPath), drMagicBytes);

                // (2b) Empty dir + skipExistingSlabs=true + NO input swap + concurrent same-name slice_00005.tiff & unrelated-DR.tiff ->
                //      MUST report publish conflict and preserve BOTH files byte-for-byte without silent overwrite!
                const QString confSlot = workRoot.filePath(QStringLiteral("same_name_conflict_slot"));
                writePlainTiffCase(confSlot);
                QTemporaryDir outConf;
                ASSERT_TRUE(outConf.isValid());
                BatchQueueItem itConf = itSn;
                itConf.inputDir = confSlot;
                itConf.outputDir = outConf.path();
                const QString conf00005 = QDir(outConf.path()).filePath(QStringLiteral("slice_00005.tiff"));
                const QString confUnrel = QDir(outConf.path()).filePath(QStringLiteral("unrelated-DR.tiff"));
                bool droppedConf = false;
                auto dropConfCb = [&](const BatchQueueProgress &bp) {
                    if (!droppedConf && bp.itemState == BatchQueueItemState::Reconstructing &&
                        bp.itemProgress.completedSlabs >= 1) {
                        writeBytesChecked(conf00005, sameNameDrBytes);
                        writeBytesChecked(confUnrel, drMagicBytes);
                        droppedConf = true;
                    }
                };
                const BatchQueueSummary confRes = runReconBatchQueue({itConf}, snOpts, nullptr, nullptr, dropConfCb, nullptr);
                EXPECT_TRUE(droppedConf);
                EXPECT_EQ(confRes.failedItems, 1);
                EXPECT_EQ(readBytes(conf00005), sameNameDrBytes) << "Concurrent same-name target must NOT be silently overwritten";
                EXPECT_EQ(readBytes(confUnrel), drMagicBytes);
                EXPECT_FALSE(QFileInfo::exists(QDir(outConf.path()).filePath(QStringLiteral("slice_00000.tiff"))));
                EXPECT_FALSE(QFileInfo::exists(QDir(outConf.path()).filePath(QStringLiteral("recon_metadata.json"))));
                EXPECT_TRUE(QDir(outConf.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());

                // (2c) Same-directory mutual exclusion via .ctstudio_recon.lock
                QTemporaryDir outLocked;
                ASSERT_TRUE(outLocked.isValid());
                QLockFile heldLock(QDir(outLocked.path()).filePath(QStringLiteral(".ctstudio_recon.lock")));
                heldLock.setStaleLockTime(0);
                ASSERT_TRUE(heldLock.tryLock(0));
                BatchQueueItem itLock = itConf;
                itLock.outputDir = outLocked.path();
                const BatchQueueSummary lockRes = runReconBatchQueue({itLock}, snOpts);
                heldLock.unlock();
                EXPECT_EQ(lockRes.failedItems, 1);
                EXPECT_TRUE(QDir(outLocked.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
            }

            // 3k) Review 6549020382 High #3: skipExistingSlabs=true + writeMetadataJson=false MUST preserve
            //     resume ledger semantics across BOTH plain CBCT AND plain Helical!
            {
                // (3k-CBCT)
                const QString nmCbctSlot = workRoot.filePath(QStringLiteral("skip_nometa_cbct"));
                writePlainTiffCase(nmCbctSlot);
                QTemporaryDir outNmCbct;
                ASSERT_TRUE(outNmCbct.isValid());
                BatchQueueItem itNmCbct;
                itNmCbct.inputDir = nmCbctSlot; itNmCbct.displayName = QStringLiteral("nm_cbct");
                itNmCbct.outputDir = outNmCbct.path();
                itNmCbct.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                itNmCbct.useCustomGeometry = true; itNmCbct.customGeometry = gPlainMan;
                itNmCbct.centerPolicy = ReconCenterPolicy::ManualFixed;
                itNmCbct.autoCor = false; itNmCbct.manualCorPx = 40.25;
                itNmCbct.autoRoi = false; itNmCbct.manualRoi = manualRoi;

                BatchQueueOptions nmOpts = qOpts;
                nmOpts.exportTemplate.skipExistingSlabs = true;
                nmOpts.exportTemplate.writeMetadataJson = false;
                nmOpts.hardwareOverrides.overrideSlabNz = true;
                nmOpts.hardwareOverrides.slabNz = 2;

                std::atomic<bool> cancelNm1{false};
                auto cancelNm1Cb = [&](const BatchQueueProgress &bp) {
                    if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                        cancelNm1.store(true);
                    }
                };
                const BatchQueueSummary nmC1 = runReconBatchQueue({itNmCbct}, nmOpts, &cancelNm1, nullptr, cancelNm1Cb, nullptr);
                ASSERT_TRUE(nmC1.canceled);
                ASSERT_TRUE(QFileInfo::exists(QDir(outNmCbct.path()).filePath(QStringLiteral("recon_metadata.json"))));

                const BatchQueueSummary nmC2 = runReconBatchQueue({itNmCbct}, nmOpts);
                EXPECT_EQ(nmC2.completedItems, 1) << nmC2.items[0].errorText.toStdString();
                EXPECT_EQ(nmC2.items[0].slicesSkipped, 2);
                EXPECT_EQ(nmC2.items[0].slicesWritten, 4);

                const BatchQueueSummary nmC3 = runReconBatchQueue({itNmCbct}, nmOpts);
                EXPECT_EQ(nmC3.completedItems, 1) << nmC3.items[0].errorText.toStdString();
                EXPECT_EQ(nmC3.items[0].slicesSkipped, 6);
                EXPECT_EQ(nmC3.items[0].slicesWritten, 0);

                // (3k-Helical) Plain synthetic Helical RAW + header.ini (4 slices, slabNz=2 -> cancel 2, skip 2+write 2, skip 4)
                const QString nmHelSlot = workRoot.filePath(QStringLiteral("skip_nometa_helical"));
                QDir().mkpath(nmHelSlot);
                const int hCols = 48, hRows = 32, hFrames = 36, hProjsPerTurn = 24;
                {
                    QFile hf(QDir(nmHelSlot).filePath(QStringLiteral("header.ini")));
                    ASSERT_TRUE(hf.open(QIODevice::WriteOnly));
                    hf.write(
                        "[Geometry]\n"
                        "fSOD=200.0\n"
                        "fSDD=400.0\n"
                        "fPixelSize=1.0\n"
                        "fVoxelSize=1.0\n"
                        "iDetCols=48\n"
                        "iDetRows=32\n"
                        "iTotalFrames=36\n"
                        "iProjsPerTurn=24\n"
                        "fPitch=12.0\n"
                        "fTurns=1.5\n"
                        "fCenterX=23.5\n"
                        "fCenterY=15.5\n");
                }
                const std::vector<float> hFrame(static_cast<std::size_t>(hRows) * hCols, 20000.0f);
                for (int i = 0; i < hFrames; ++i) {
                    QFile rf(QDir(nmHelSlot).filePath(QStringLiteral("h_%1.raw").arg(i, 4, 10, QLatin1Char('0'))));
                    ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
                    rf.write(reinterpret_cast<const char *>(hFrame.data()), static_cast<qint64>(hFrame.size() * sizeof(float)));
                }
                ReconGeometry gHel = scanReconDataset(nmHelSlot).detectedGeometry;
                gHel.modality = ReconModality::Helical;
                gHel.detCols = hCols; gHel.detRows = hRows; gHel.totalFrames = hFrames;
                gHel.projsPerTurn = hProjsPerTurn; gHel.pitchMmPerTurn = 12.0; gHel.turns = 1.5;
                gHel.sodMm = 200.0; gHel.sddMm = 400.0; gHel.pixelWidthMm = 1.0; gHel.pixelHeightMm = 1.0;
                gHel.voxelWidthMm = 1.0; gHel.voxelHeightMm = 1.0;
                gHel.uCorPx = 23.5; gHel.vCenterPx = 15.5;
                gHel.rawHeaderBytes = 0; gHel.rawPixelType = RawProjectionPixelType::Float32;
                gHel.darkFlat.airMode = AirFieldMode::FixedScalar; gHel.darkFlat.airFixedValue = 20000.0;
                gHel.centerPolicy = ReconCenterPolicy::ManualFixed;

                QTemporaryDir outNmHel;
                ASSERT_TRUE(outNmHel.isValid());
                BatchQueueItem itNmHel;
                itNmHel.inputDir = nmHelSlot; itNmHel.displayName = QStringLiteral("nm_helical");
                itNmHel.outputDir = outNmHel.path();
                itNmHel.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
                itNmHel.useCustomGeometry = true; itNmHel.customGeometry = gHel;
                itNmHel.centerPolicy = ReconCenterPolicy::ManualFixed;
                itNmHel.autoCor = false; itNmHel.manualCorPx = 23.5;
                itNmHel.autoRoi = false; itNmHel.manualRoi = ReconRoiBox{-10.0, 10.0, -10.0, 10.0, 4.0, 8.0}; // 4 slices

                BatchQueueOptions nmHelOpts = nmOpts;
                nmHelOpts.preferredBackend = ReconBackendKind::NativeKatsevichCpu;
                nmHelOpts.exportTemplate.backend = ReconBackendKind::NativeKatsevichCpu;

                std::atomic<bool> cancelHel1{false};
                auto cancelHel1Cb = [&](const BatchQueueProgress &bp) {
                    if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                        cancelHel1.store(true);
                    }
                };
                const BatchQueueSummary nmH1 = runReconBatchQueue({itNmHel}, nmHelOpts, &cancelHel1, nullptr, cancelHel1Cb, nullptr);
                ASSERT_TRUE(nmH1.canceled) << nmH1.items[0].errorText.toStdString();
                ASSERT_TRUE(QFileInfo::exists(QDir(outNmHel.path()).filePath(QStringLiteral("recon_metadata.json"))));

                const BatchQueueSummary nmH2 = runReconBatchQueue({itNmHel}, nmHelOpts);
                EXPECT_EQ(nmH2.completedItems, 1) << nmH2.items[0].errorText.toStdString();
                EXPECT_EQ(nmH2.items[0].slicesSkipped, 2);
                EXPECT_EQ(nmH2.items[0].slicesWritten, 2);

                const BatchQueueSummary nmH3 = runReconBatchQueue({itNmHel}, nmHelOpts);
                EXPECT_EQ(nmH3.completedItems, 1) << nmH3.items[0].errorText.toStdString();
                EXPECT_EQ(nmH3.items[0].slicesSkipped, 4);
                EXPECT_EQ(nmH3.items[0].slicesWritten, 0);
            }
        }
    }
}

namespace {

struct PlainPublishTestFixture {
    QTemporaryDir workRoot;
    QString scanDirA;
    QString scanDirSib;
    ReconGeometry geomA;
    ReconRoiBox roi6{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0}; // 40x40x6 at 1 mm
    QByteArray externalDr80x48Bytes;

    bool init() {
        if (!workRoot.isValid()) return false;
        const int rawW = 80, rawH = 48, nViews = 36;
        const double i0Val = 40000.0;
        const ReconRoiBox pRoi{-18.0, 18.0, -18.0, 18.0, -4.0, 4.0};
        const auto phantom = makeCylinderPinPhantom(pRoi.nx(1.0), pRoi.ny(1.0), pRoi.nz(1.0),
                                                    pRoi.xMinMm, pRoi.yMinMm, pRoi.zMinMm,
                                                    1.0, 1.0, 13.0, 6.0, -4.0);
        ReconGeometry gFwd;
        gFwd.modality = ReconModality::ConeBeam;
        gFwd.sodMm = 200.0; gFwd.sddMm = 400.0;
        gFwd.pixelWidthMm = 1.0; gFwd.pixelHeightMm = 1.0;
        gFwd.voxelWidthMm = 1.0; gFwd.voxelHeightMm = 1.0;
        gFwd.detCols = rawW; gFwd.detRows = rawH;
        gFwd.totalFrames = nViews; gFwd.startAngleDeg = 0.0; gFwd.angularSpanDeg = 360.0;
        gFwd.rotationDir = RotationDirection::Clockwise; gFwd.verticalFlip = false;
        gFwd.uCorPx = 39.5; gFwd.vCenterPx = 23.5;
        gFwd.anglesDeg.resize(static_cast<std::size_t>(nViews));
        for (int i = 0; i < nViews; ++i) gFwd.anglesDeg[static_cast<std::size_t>(i)] = static_cast<double>(i) * 10.0;

        LeapReconBackend cpuLeap(/*forceCpu=*/true);
        const auto fp = cpuLeap.forwardProjectVolume(gFwd, pRoi, phantom, HardwareProfile::CpuOnly);
        if (!fp.ok) return false;

        auto writePlainDir = [&](const QString &dir) -> bool {
            QDir(dir).removeRecursively();
            QDir().mkpath(QDir(dir).filePath(QStringLiteral("Projections")));
            const QJsonObject gJson{
                {QStringLiteral("modality"), QStringLiteral("ConeBeam")},
                {QStringLiteral("sodMm"), 200.0}, {QStringLiteral("sddMm"), 400.0},
                {QStringLiteral("pixelWidthMm"), 1.0}, {QStringLiteral("pixelHeightMm"), 1.0},
                {QStringLiteral("voxelWidthMm"), 0.5}, {QStringLiteral("voxelHeightMm"), 0.5},
                {QStringLiteral("detCols"), rawW}, {QStringLiteral("detRows"), rawH},
                {QStringLiteral("totalFrames"), nViews}, {QStringLiteral("startAngleDeg"), 0.0},
                {QStringLiteral("angularSpanDeg"), 360.0}, {QStringLiteral("rotationDir"), QStringLiteral("CW")},
                {QStringLiteral("verticalFlip"), false}, {QStringLiteral("uCorPx"), 39.5}, {QStringLiteral("vCenterPx"), 23.5}};
            QFile gf(QDir(dir).filePath(QStringLiteral("geometry.json")));
            if (!gf.open(QIODevice::WriteOnly)) return false;
            gf.write(QJsonDocument(gJson).toJson(QJsonDocument::Indented));
            const std::size_t fn = static_cast<std::size_t>(rawW) * rawH;
            for (int i = 0; i < nViews; ++i) {
                std::vector<float> pix(fn, 0.0f);
                for (std::size_t k = 0; k < fn; ++k) {
                    pix[k] = static_cast<float>(std::clamp(
                        i0Val * std::exp(-static_cast<double>(fp.projections[static_cast<std::size_t>(i) * fn + k])),
                        1.0, 65535.0));
                }
                if (!helical::saveSliceTiffUInt16(
                        QDir(dir).filePath(QStringLiteral("Projections/P_%1.tif").arg(i + 1, 4, 10, QLatin1Char('0'))),
                        pix.data(), rawW, rawH, 1.0, 0.0f, 65535.0f)) {
                    return false;
                }
            }
            return true;
        };

        scanDirA = workRoot.filePath(QStringLiteral("plain_A"));
        scanDirSib = workRoot.filePath(QStringLiteral("plain_sib"));
        if (!writePlainDir(scanDirA) || !writePlainDir(scanDirSib)) return false;

        geomA = scanReconDataset(scanDirA).detectedGeometry;
        geomA.centerPolicy = ReconCenterPolicy::ManualFixed;
        geomA.uCorPx = 40.25; geomA.vCenterPx = 20.25;
        geomA.voxelWidthMm = 1.0; geomA.voxelHeightMm = 1.0;

        // Build a real 80x48 U16 TIFF external DR sample for byte-for-byte identity & dimension checks.
        const QString drSamplePath = workRoot.filePath(QStringLiteral("dr_80x48.tiff"));
        std::vector<float> drPix(static_cast<std::size_t>(rawW) * rawH, 12345.0f);
        for (int i = 0; i < rawW * rawH; ++i) drPix[static_cast<std::size_t>(i)] = static_cast<float>((i * 37) % 60000);
        if (!helical::saveSliceTiffUInt16(drSamplePath, drPix.data(), rawW, rawH, 1.0, 0.0f, 65535.0f)) return false;
        QFile f(drSamplePath);
        if (!f.open(QIODevice::ReadOnly)) return false;
        externalDr80x48Bytes = f.readAll();
        return !externalDr80x48Bytes.isEmpty();
    }

    BatchQueueItem makeItem(const QString &inDir, const QString &outDir, const ReconRoiBox &roi) const {
        BatchQueueItem it;
        it.inputDir = inDir; it.displayName = QFileInfo(inDir).fileName();
        it.outputDir = outDir;
        it.expectedDatasetKind = ExpectedDatasetKind::ConfirmedNonV1;
        it.useCustomGeometry = true; it.customGeometry = geomA;
        it.centerPolicy = ReconCenterPolicy::ManualFixed;
        it.autoCor = false; it.manualCorPx = 40.25;
        it.autoRoi = false; it.manualRoi = roi;
        return it;
    }

    static BatchQueueOptions makeOpts(bool skipExisting, bool writeMeta, int slabNz = 2) {
        BatchQueueOptions o;
        o.exportTemplate.bitDepth = OutputBitDepth::UInt16;
        o.exportTemplate.backend = ReconBackendKind::LeapCpu;
        o.exportTemplate.skipExistingSlabs = skipExisting;
        o.exportTemplate.writeMetadataJson = writeMeta;
        o.hardwareProfile = HardwareProfile::CpuOnly;
        o.preferredBackend = ReconBackendKind::LeapCpu;
        o.hardwareOverrides.overrideSlabNz = true;
        o.hardwareOverrides.slabNz = slabNz;
        return o;
    }

    static QByteArray readFileBytes(const QString &p) {
        QFile f(p);
        return f.open(QIODevice::ReadOnly) ? f.readAll() : QByteArray{};
    }

    static QString findSingleStageDir(const QString &outDir) {
        const QStringList stages = QDir(outDir).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden);
        return stages.size() == 1 ? QDir(outDir).filePath(stages.first()) : QString();
    }
};

} // namespace

TEST(CtReconStreaming, NonV1NormalResumeRefusesOverwritingUncommittedSameNameFile) {
    // Review 6549749971 Blocker #1: Normal resume (no input swap!) MUST NOT silently overwrite an
    // uncommitted same-name external DR (slice_00005.tiff), whether placed BEFORE resume OR dropped
    // concurrently during slab 2 callback. Sibling row in the same batch MUST still complete 6/6.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());

    for (int timing = 0; timing < 2; ++timing) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);
        const auto opts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);

        // Produce valid partial resumable output [0..1] by canceling cleanly after slab 1/3
        std::atomic<bool> cancelS1{false};
        auto cancelCb = [&](const BatchQueueProgress &bp) {
            if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                cancelS1.store(true);
            }
        };
        ASSERT_TRUE(runReconBatchQueue({item0}, opts, &cancelS1, nullptr, cancelCb, nullptr).canceled);
        const QByteArray orig0 = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff")));
        const QByteArray orig1 = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00001.tiff")));
        const QByteArray origMeta = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json")));
        ASSERT_FALSE(orig0.isEmpty() || orig1.isEmpty() || origMeta.isEmpty());

        const QString dr5Path = QDir(out0.path()).filePath(QStringLiteral("slice_00005.tiff"));
        if (timing == 0) {
            writeBytesChecked(dr5Path, fx.externalDr80x48Bytes);
        }
        bool droppedMid = (timing == 0);
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (timing == 1 && !droppedMid && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                writeBytesChecked(dr5Path, fx.externalDr80x48Bytes);
                droppedMid = true;
            }
        };
        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, opts, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(droppedMid) << "timing=" << timing;
        EXPECT_EQ(sum.failedItems, 1) << "timing=" << timing;
        EXPECT_EQ(sum.completedItems, 1) << "timing=" << timing;
        EXPECT_EQ(sum.items[0].state, BatchQueueItemState::Failed) << "timing=" << timing;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(dr5Path), fx.externalDr80x48Bytes) << "timing=" << timing;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff"))), orig0);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00001.tiff"))), orig1);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))), origMeta);
        for (int k = 2; k <= 4; ++k) {
            EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
        }
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "timing=" << timing;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "timing=" << timing;
    }
}

TEST(CtReconStreaming, NonV1OverwriteRefusesDirectoryTargetsPreservingTree) {
    // Review 6549749971 Blocker #2: Overwrite export MUST reject non-regular targets (directories) at
    // slice_00003.tiff or recon_metadata.json (pre-existing OR created mid-run) and preserve the full
    // directory tree & inner independent-DR.tiff byte-for-byte.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto opts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    const QStringList targetNames{
        QStringLiteral("slice_00003.tiff"),
        QStringLiteral("recon_metadata.json"),
        QStringLiteral("slice_00003.tiff")}; // case 2 = created concurrently mid-run
    for (int tc = 0; tc < 3; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const QString nestedDr = QDir(out0.path()).filePath(QStringLiteral("%1/extra/independent-DR.tiff").arg(targetNames[tc]));
        if (tc < 2) {
            writeBytesChecked(nestedDr, fx.externalDr80x48Bytes);
        }
        bool createdMid = (tc < 2);
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (tc == 2 && !createdMid && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                writeBytesChecked(nestedDr, fx.externalDr80x48Bytes);
                createdMid = true;
            }
        };
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);
        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, opts, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(createdMid) << "tc=" << tc;
        EXPECT_EQ(sum.failedItems, 1) << "tc=" << tc;
        EXPECT_EQ(sum.completedItems, 1) << "tc=" << tc;
        EXPECT_TRUE(QFileInfo(QDir(out0.path()).filePath(targetNames[tc])).isDir()) << "tc=" << tc;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(nestedDr), fx.externalDr80x48Bytes) << "tc=" << tc;
        EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff")))) << "tc=" << tc;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty()) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
    }
}

TEST(CtReconStreaming, NonV1StagedMissingOrTamperedSliceBlockedAndPreservesPriorVolume) {
    // Review 6549749971 Blocker #3: Missing or externally replaced staged slice (slice_00001.tiff)
    // MUST abort publish BEFORE evicting any prior file:
    //   (0) Empty dir + remove staged slice_00001.tiff -> Failed, 0 published slices/meta;
    //   (1) Prior width-40 6-slice volume, overwrite with width 34 + remove staged slice_00001.tiff -> Failed, all 6 prior slices + meta byte-for-byte intact;
    //   (2) Prior width-40 6-slice volume, overwrite with width 34 + replace staged slice_00001.tiff with 80x48 TIFF -> Failed, all 6 prior slices + meta byte-for-byte intact.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const ReconRoiBox roi34{-17.0, 17.0, -17.0, 17.0, -3.0, 3.0}; // 34x34x6 at 1 mm
    const auto optsOv = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    for (int tc = 0; tc < 3; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        std::vector<QByteArray> priorSlices(6);
        QByteArray priorMeta;
        if (tc > 0) {
            const auto initSum = runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsOv);
            ASSERT_EQ(initSum.completedItems, 1);
            for (int k = 0; k < 6; ++k) {
                priorSlices[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                    QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
                ASSERT_FALSE(priorSlices[static_cast<std::size_t>(k)].isEmpty());
            }
            priorMeta = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json")));
            ASSERT_FALSE(priorMeta.isEmpty());
        }

        bool tampered = false;
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (!tampered && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                const QString stDir = PlainPublishTestFixture::findSingleStageDir(out0.path());
                ASSERT_FALSE(stDir.isEmpty());
                const QString stSl1 = QDir(stDir).filePath(QStringLiteral("slice_00001.tiff"));
                ASSERT_TRUE(QFileInfo::exists(stSl1));
                if (tc == 0 || tc == 1) {
                    ASSERT_TRUE(QFile::remove(stSl1));
                } else {
                    writeBytesChecked(stSl1, fx.externalDr80x48Bytes);
                }
                tampered = true;
            }
        };
        const ReconRoiBox activeRoi = (tc == 0) ? fx.roi6 : roi34;
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), activeRoi);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);
        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, optsOv, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(tampered) << "tc=" << tc;
        EXPECT_EQ(sum.failedItems, 1) << "tc=" << tc;
        EXPECT_EQ(sum.completedItems, 1) << "tc=" << tc;
        EXPECT_EQ(sum.items[0].slicesWritten, 0) << "tc=" << tc;
        EXPECT_EQ(sum.items[0].totalSlices, 0) << "tc=" << tc;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty()) << "tc=" << tc;
        if (tc == 0) {
            EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
            EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))));
        } else {
            for (int k = 0; k < 6; ++k) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                              QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                          priorSlices[static_cast<std::size_t>(k)])
                    << "tc=" << tc << " slice=" << k;
            }
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))), priorMeta);
        }
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
    }
}

TEST(CtReconStreaming, NonV1OverwriteShrinkZEvictsOwnedTailsReversiblyAndRejectsUnownedTail) {
    // Review 6549749971 High #4: Shrinking Z on overwrite (6 slices -> 4 slices) MUST:
    //   - On failure (locked old tail slice_00004.tiff or metadata): restore ALL 6 old slices + old metadata byte-for-byte;
    //   - On success: leave ONLY new 4 slices (0..3) + updated metadata (ledger-owned old 4..5 evicted cleanly);
    //   - When an unowned extra tail file exists (not matching prior ledger): reject overwrite & keep all files intact!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const ReconRoiBox roi4{-20.0, 20.0, -20.0, 20.0, -2.0, 2.0}; // 40x40x4 at 1 mm
    const ReconRoiBox roi2{-20.0, 20.0, -20.0, 20.0, -1.0, 1.0}; // 40x40x2 at 1 mm
    const auto optsOv = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    QTemporaryDir out0, out1;
    ASSERT_TRUE(out0.isValid() && out1.isValid());
    const auto initSum = runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsOv);
    ASSERT_EQ(initSum.completedItems, 1);
    ASSERT_EQ(initSum.items[0].slicesWritten, 6);

    std::vector<QByteArray> orig6(6);
    for (int k = 0; k < 6; ++k) {
        orig6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
            QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        ASSERT_FALSE(orig6[static_cast<std::size_t>(k)].isEmpty());
    }
    const QString metaPath = QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"));
    const QByteArray origMeta = PlainPublishTestFixture::readFileBytes(metaPath);

#ifdef Q_OS_WIN
    // (1) Failure during shrink-Z overwrite (lock old tail slice_00004.tiff) -> ALL 6 old slices + metadata restored!
    {
        const QString lockTail = QDir(out0.path()).filePath(QStringLiteral("slice_00004.tiff"));
        const std::wstring wLock = QDir::toNativeSeparators(lockTail).toStdWString();
        HANDLE h = ::CreateFileW(wLock.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                 OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        ASSERT_NE(h, INVALID_HANDLE_VALUE);
        const auto failShrink = runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), roi4)}, optsOv);
        ::CloseHandle(h);
        EXPECT_EQ(failShrink.failedItems, 1);
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      orig6[static_cast<std::size_t>(k)])
                << "slice " << k;
        }
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), origMeta);
    }
#endif

    // (2) Success shrinking Z from 6 -> 4 -> ONLY slice_00000..00003.tiff remain (4..5 cleanly evicted), sibling completes 6/6!
    {
        const auto okShrink = runReconBatchQueue(
            {fx.makeItem(fx.scanDirA, out0.path(), roi4), fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6)}, optsOv);
        EXPECT_EQ(okShrink.completedItems, 2) << okShrink.items[0].errorText.toStdString();
        EXPECT_EQ(okShrink.items[0].slicesWritten, 4);
        EXPECT_EQ(okShrink.items[1].slicesWritten, 6);
        const QStringList remainingTifs = QDir(out0.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files, QDir::Name);
        EXPECT_EQ(remainingTifs.size(), 4);
        EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_00004.tiff"))));
        EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_00005.tiff"))));
    }

    // (3) Unowned external tail file (slice_00005.tiff not in current 4-slice ledger) -> shrinking Z to 2 slices MUST fail
    //     and preserve both the unowned tail file AND the current 4-slice volume byte-for-byte!
    {
        const QString unownedTail = QDir(out0.path()).filePath(QStringLiteral("slice_00005.tiff"));
        writeBytesChecked(unownedTail, fx.externalDr80x48Bytes);
        std::vector<QByteArray> cur4(4);
        for (int k = 0; k < 4; ++k) {
            cur4[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        }
        const QByteArray curMeta = PlainPublishTestFixture::readFileBytes(metaPath);

        const auto rejSum = runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), roi2)}, optsOv);
        EXPECT_EQ(rejSum.failedItems, 1);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(unownedTail), fx.externalDr80x48Bytes);
        for (int k = 0; k < 4; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      cur4[static_cast<std::size_t>(k)]);
        }
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), curMeta);
    }
}

TEST(CtReconStreaming, NonV1ShrinkZMidRunTailSwapAndNewTailPreservedAndBackupVerified) {
    // Review 6550513859 Blocker #1:
    //   (1) Shrink-Z overwrite (6 -> 4): during slab 1 callback, replace official slice_00005.tiff with
    //       external 80x48 DR -> publish MUST fail before commit, DR preserved byte-for-byte, 0..4 + meta intact,
    //       sibling completes 6/6.
    //   (2) Shrink-Z overwrite (6 -> 4): during slab 1 callback, drop brand-new slice_00006.tiff (80x48 DR) ->
    //       publish MUST fail, slice_00006.tiff + 0..5 + meta intact, sibling completes 6/6.
    //   (3) Direct Phase-1 TOCTOU post-evacuation backup check: swap slice_00005.tiff right between Phase 0 and
    //       Phase 1 -> backup verification detects mismatch inside _prev_backup/, rolls back all backed-up files,
    //       restores external DR byte-for-byte; and if restore is blocked by a conflicting file at dst, _prev_backup/
    //       is NEVER recursively deleted!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const ReconRoiBox roi4{-20.0, 20.0, -20.0, 20.0, -2.0, 2.0}; // 40x40x4 at 1 mm
    const auto optsOv = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    for (int mode = 0; mode < 2; ++mode) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsOv).completedItems, 1);

        std::vector<QByteArray> orig6(6);
        for (int k = 0; k < 6; ++k) {
            orig6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
            ASSERT_FALSE(orig6[static_cast<std::size_t>(k)].isEmpty());
        }
        const QString metaPath = QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray origMeta = PlainPublishTestFixture::readFileBytes(metaPath);

        bool injected = false;
        const QString targetTail = QDir(out0.path()).filePath(
            mode == 0 ? QStringLiteral("slice_00005.tiff") : QStringLiteral("slice_00006.tiff"));
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (!injected && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                if (mode == 0) {
                    ASSERT_TRUE(QFile::remove(targetTail));
                }
                writeBytesChecked(targetTail, fx.externalDr80x48Bytes);
                injected = true;
            }
        };
        const BatchQueueSummary sum = runReconBatchQueue(
            {fx.makeItem(fx.scanDirA, out0.path(), roi4), fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6)},
            optsOv, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(injected) << "mode=" << mode;
        EXPECT_EQ(sum.failedItems, 1) << "mode=" << mode;
        EXPECT_EQ(sum.completedItems, 1) << "mode=" << mode;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(targetTail), fx.externalDr80x48Bytes) << "mode=" << mode;
        const int intactEnd = (mode == 0) ? 5 : 6;
        for (int k = 0; k < intactEnd; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      orig6[static_cast<std::size_t>(k)])
                << "mode=" << mode << " k=" << k;
        }
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), origMeta) << "mode=" << mode;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "mode=" << mode;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "mode=" << mode;
    }

    // (3) Direct Phase-1 TOCTOU post-evacuation verification rollback test:
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        const QString stageDir = QDir(dir.path()).filePath(QStringLiteral(".ctstudio_stage_toctou"));
        ASSERT_TRUE(QDir().mkpath(stageDir));

        const QByteArray old0("OLD-SLICE-0-BYTES");
        const QByteArray new0("NEW-SLICE-0-BYTES");
        const QByteArray oldTail("OLD-OWNED-TAIL-5-BYTES");
        const QString dst0 = QDir(dir.path()).filePath(QStringLiteral("slice_00000.tiff"));
        const QString src0 = QDir(stageDir).filePath(QStringLiteral("slice_00000.tiff"));
        const QString dst5 = QDir(dir.path()).filePath(QStringLiteral("slice_00005.tiff"));
        writeBytesChecked(dst0, old0);
        writeBytesChecked(src0, new0);
        writeBytesChecked(dst5, oldTail);

        helical::CommittedSliceRecord oldTailRec;
        ASSERT_TRUE(helical::computeSliceFileRecord(dst5, &oldTailRec));

        detail::CommitEntry c0;
        c0.src = src0;
        c0.dst = dst0;
        c0.name = QStringLiteral("slice_00000.tiff");
        c0.allowReplace = true;
        std::vector<detail::CommitEntry> commits{c0};
        std::vector<detail::EvictEntry> evictions{
            {dst5, QStringLiteral("slice_00005.tiff"), /*verifyBackupRecord=*/true, false, oldTailRec}};

        QString pubMeta, pubErr;
        int residual = 0;
        const bool ok = detail::publishStagedResultSetTransactionally(
            stageDir, dir.path(), commits, evictions, /*publishMetadata=*/false,
            &pubMeta, &pubErr, &residual, {}, [&]() {
                // Inject race AFTER Phase 0 passed, right BEFORE Phase 1 evacuates dst5 -> _prev_backup!
                ASSERT_TRUE(QFile::remove(dst5));
                writeBytesChecked(dst5, fx.externalDr80x48Bytes);
            });
        EXPECT_FALSE(ok);
        EXPECT_EQ(residual, 0);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(dst0), old0);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(dst5), fx.externalDr80x48Bytes);
        EXPECT_FALSE(QDir(stageDir).exists());
    }
}

TEST(CtReconStreaming, NonV1ResumeDistinguishesPreStartDamageFromMidRunExternalSwap) {
    // Review 6550513859 Blocker #2:
    //   (0) Main bug: slice 0 intact at resume start -> swapped mid-run (slab 2 callback) to 80x48 DR ->
    //       MUST fail publish, preserve DR at slice_00000.tiff byte-for-byte, keep slice_00001 + meta intact,
    //       leak 0 of slices 2..5, sibling completes 6/6.
    //   (1) Control A: slice 0 deleted BEFORE resume start -> resume repairs 0 and completes 6/6.
    //   (2) Control B: slice 0 corrupted BEFORE resume start -> resume repairs 0 and completes 6/6.
    //   (3) Pre-start corrupt slice 0 swapped AGAIN mid-run to external 80x48 DR -> fails & preserves external DR!
    //   (4) Pre-start missing slice 0 filled mid-run with external 80x48 DR -> fails & preserves external DR!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsRes = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);

    for (int tc = 0; tc < 5; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);

        // Produce valid partial resumable output [0..1]
        std::atomic<bool> cancelS1{false};
        auto cancelCb = [&](const BatchQueueProgress &bp) {
            if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                cancelS1.store(true);
            }
        };
        ASSERT_TRUE(runReconBatchQueue({item0}, optsRes, &cancelS1, nullptr, cancelCb, nullptr).canceled);

        const QString s0Path = QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff"));
        const QString s1Path = QDir(out0.path()).filePath(QStringLiteral("slice_00001.tiff"));
        const QString metaPath = QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray orig0 = PlainPublishTestFixture::readFileBytes(s0Path);
        const QByteArray orig1 = PlainPublishTestFixture::readFileBytes(s1Path);
        const QByteArray origMeta = PlainPublishTestFixture::readFileBytes(metaPath);
        ASSERT_FALSE(orig0.isEmpty() || orig1.isEmpty() || origMeta.isEmpty());

        if (tc == 1 || tc == 4) {
            ASSERT_TRUE(QFile::remove(s0Path));
        } else if (tc == 2 || tc == 3) {
            QByteArray corrupt = orig0;
            corrupt[corrupt.size() - 1] = static_cast<char>(corrupt[corrupt.size() - 1] ^ 0x5A);
            corrupt.chop(16);
            writeBytesChecked(s0Path, corrupt);
        }

        const bool expectMidSwap = (tc == 0 || tc == 3 || tc == 4);
        bool swappedMid = !expectMidSwap;
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (expectMidSwap && !swappedMid && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                if (QFileInfo::exists(s0Path)) {
                    ASSERT_TRUE(QFile::remove(s0Path));
                }
                writeBytesChecked(s0Path, fx.externalDr80x48Bytes);
                swappedMid = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, optsRes, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(swappedMid) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty())
            << "tc=" << tc;

        if (expectMidSwap) {
            EXPECT_EQ(sum.failedItems, 1) << "tc=" << tc;
            EXPECT_EQ(sum.completedItems, 1) << "tc=" << tc;
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s0Path), fx.externalDr80x48Bytes) << "tc=" << tc;
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s1Path), orig1) << "tc=" << tc;
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), origMeta) << "tc=" << tc;
            for (int k = 2; k <= 5; ++k) {
                EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))))
                    << "tc=" << tc << " k=" << k;
            }
        } else {
            EXPECT_EQ(sum.completedItems, 2) << "tc=" << tc << " err=" << sum.items[0].errorText.toStdString();
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s0Path), orig0) << "tc=" << tc;
            for (int k = 0; k < 6; ++k) {
                const QString p = QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')));
                EXPECT_TRUE(helical::validateExistingSliceTiff(p, 40, 40, OutputBitDepth::UInt16)) << "tc=" << tc << " k=" << k;
            }
        }
    }
}

TEST(CtReconStreaming, NonV1SameSpecPixelTamperBlockedRegardlessOfMetadataOption) {
    // Review 6550513859 High #3:
    //   Tampering 32 bytes (16 pixels) in the pixel payload of staged slice_00001.tiff (keeping valid
    //   40x40 U16 same-byte-size TIFF!) MUST be caught and blocked BEFORE touching prior volume under BOTH:
    //     - writeMetadataJson=false, skipExistingSlabs=false; AND
    //     - writeMetadataJson=true,  skipExistingSlabs=false.
    //   And clean runs confirm writeMetadataJson=false does NOT leave recon_metadata.json in officialOutDir
    //   (and evicts prior stale recon_metadata.json), whereas writeMetadataJson=true retains it.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsSeed = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    for (const bool writeMeta : {false, true}) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsSeed).completedItems, 1);

        std::vector<QByteArray> prior6(6);
        for (int k = 0; k < 6; ++k) {
            prior6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
            ASSERT_FALSE(prior6[static_cast<std::size_t>(k)].isEmpty());
        }
        const QString metaPath = QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray priorMeta = PlainPublishTestFixture::readFileBytes(metaPath);

        const auto optsRun = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, writeMeta, 2);
        bool tampered = false;
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (!tampered && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 2) {
                const QString stDir = PlainPublishTestFixture::findSingleStageDir(out0.path());
                ASSERT_FALSE(stDir.isEmpty());
                const QString stSl1 = QDir(stDir).filePath(QStringLiteral("slice_00001.tiff"));
                QByteArray bytes = PlainPublishTestFixture::readFileBytes(stSl1);
                ASSERT_GT(bytes.size(), 64);
                // Flip 32 bytes (16 uint16 pixels) in the pixel payload while keeping exact TIFF size & spec!
                // Baseline saveSliceTiffUInt16 stores pixels before trailing IFD or inside strip; modify middle pixel bytes.
                const int offset = std::min(256, static_cast<int>(bytes.size()) - 64);
                for (int i = 0; i < 32; ++i) {
                    bytes[offset + i] = static_cast<char>(bytes[offset + i] ^ 0xFF);
                }
                writeBytesChecked(stSl1, bytes);
                ASSERT_TRUE(helical::validateExistingSliceTiff(stSl1, 40, 40, OutputBitDepth::UInt16));
                tampered = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue(
            {fx.makeItem(fx.scanDirA, out0.path(), fx.roi6), fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6)},
            optsRun, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(tampered) << "writeMeta=" << writeMeta;
        EXPECT_EQ(sum.failedItems, 1) << "writeMeta=" << writeMeta;
        EXPECT_EQ(sum.completedItems, 1) << "writeMeta=" << writeMeta;
        EXPECT_EQ(sum.items[0].slicesWritten, 0) << "writeMeta=" << writeMeta;
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      prior6[static_cast<std::size_t>(k)])
                << "writeMeta=" << writeMeta << " k=" << k;
        }
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), priorMeta) << "writeMeta=" << writeMeta;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "writeMeta=" << writeMeta;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "writeMeta=" << writeMeta;

        // Clean run without tamper: writeMeta=false MUST succeed 6/6 AND omit recon_metadata.json (evicting prior);
        // writeMeta=true MUST succeed 6/6 AND retain recon_metadata.json.
        const BatchQueueSummary cleanSum = runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsRun);
        EXPECT_EQ(cleanSum.completedItems, 1) << "writeMeta=" << writeMeta << " err=" << cleanSum.items[0].errorText.toStdString();
        EXPECT_EQ(cleanSum.items[0].slicesWritten, 6) << "writeMeta=" << writeMeta;
        EXPECT_EQ(QFileInfo::exists(metaPath), writeMeta) << "writeMeta=" << writeMeta;
    }
}

TEST(CtReconStreaming, NonV1PostValidateBeforePhase1TamperAndTailDropRolledBack) {
    // Review 6551237411 Blocker #1 & High #2 (beforePhase1Hook):
    //   After captureStartupTargetSnapshot -> validateStagedOutputsBeforePublish -> buildPublishPlanBeforeCommit
    //   all succeed on real exported 6-slice volumes, inject faults inside beforePhase1Hook for BOTH
    //   publishMetadata=false and publishMetadata=true:
    //     (A) Modify 32 bytes (16 uint16 pixels) in staged slice_00001.tiff -> Phase 3 detects SHA-256 mismatch
    //         BEFORE deleting _prev_backup/, rolls back completely (residual=0), preserves prior 6 slices + meta!
    //     (B) Drop unauthorized external slice_00006.tiff into officialOutDir -> Phase 3 detects out-of-range
    //         index, rolls back completely (residual=0), preserves both external slice_00006.tiff AND prior volume!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsSeed = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    // Build a real donor staged volume (scanDirSib -> distinct pixels from scanDirA)
    QTemporaryDir donorDir;
    ASSERT_TRUE(donorDir.isValid());
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirSib, donorDir.path(), fx.roi6)}, optsSeed).completedItems, 1);

    for (const bool publishMeta : {false, true}) {
        for (int faultMode = 0; faultMode < 2; ++faultMode) {
            QTemporaryDir outDir;
            ASSERT_TRUE(outDir.isValid());
            ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, outDir.path(), fx.roi6)}, optsSeed).completedItems, 1);

            std::vector<QByteArray> prior6(6);
            for (int k = 0; k < 6; ++k) {
                prior6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                    QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
                ASSERT_FALSE(prior6[static_cast<std::size_t>(k)].isEmpty());
            }
            const QString metaPath = QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"));
            const QByteArray priorMeta = PlainPublishTestFixture::readFileBytes(metaPath);

            const QString stageDir = QDir(outDir.path()).filePath(QStringLiteral(".ctstudio_stage_phase3test"));
            ASSERT_TRUE(QDir().mkpath(stageDir));
            for (int k = 0; k < 6; ++k) {
                const QString name = QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'));
                ASSERT_TRUE(QFile::copy(QDir(donorDir.path()).filePath(name), QDir(stageDir).filePath(name)));
            }
            ASSERT_TRUE(QFile::copy(QDir(donorDir.path()).filePath(QStringLiteral("recon_metadata.json")),
                                    QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"))));

            detail::ResumeTargetSnapshot snap;
            bool canceled = false;
            QString err;
            ASSERT_TRUE(detail::captureStartupTargetSnapshot(
                outDir.path(), QStringLiteral("slice_"), 40, 40, 6, OutputBitDepth::UInt16,
                /*skipExistingSlabs=*/false, nullptr, &snap, &canceled, &err))
                << err.toStdString();

            helical::OfflineSlabLedger stagedLedger;
            std::vector<int> reqIndices;
            ASSERT_TRUE(detail::validateStagedOutputsBeforePublish(
                stageDir, QStringLiteral("slice_"), /*resOk=*/true, 40, 40, 6, OutputBitDepth::UInt16,
                nullptr, &stagedLedger, &reqIndices, &canceled, &err))
                << err.toStdString();

            std::vector<detail::CommitEntry> commitList;
            std::vector<detail::EvictEntry> staleEvictions;
            ASSERT_TRUE(detail::buildPublishPlanBeforeCommit(
                outDir.path(), stageDir, QStringLiteral("slice_"), 6,
                /*skipExistingSlabs=*/false, publishMeta, snap, stagedLedger, reqIndices,
                &commitList, &staleEvictions, &err))
                << err.toStdString();

            detail::PublishFinalVerifySpec finalSpec;
            finalSpec.enabled = true;
            finalSpec.filePrefix = QStringLiteral("slice_");
            finalSpec.expectedNx = 40;
            finalSpec.expectedNy = 40;
            finalSpec.expectedNz = 6;
            finalSpec.expectedBitDepth = OutputBitDepth::UInt16;
            finalSpec.allowedIndices.insert(reqIndices.begin(), reqIndices.end());
            finalSpec.expectedLedger = stagedLedger;

            const QString extraTail = QDir(outDir.path()).filePath(QStringLiteral("slice_00006.tiff"));
            QString pubMeta, pubErr;
            int residual = -1;
            const bool ok = detail::publishStagedResultSetTransactionally(
                stageDir, outDir.path(), commitList, staleEvictions, publishMeta,
                &pubMeta, &pubErr, &residual, finalSpec, [&]() {
                    if (faultMode == 0) {
                        const QString stSl1 = QDir(stageDir).filePath(QStringLiteral("slice_00001.tiff"));
                        QByteArray bytes = PlainPublishTestFixture::readFileBytes(stSl1);
                        ASSERT_GT(bytes.size(), 64);
                        const int offset = std::min(256, static_cast<int>(bytes.size()) - 64);
                        for (int i = 0; i < 32; ++i) {
                            bytes[offset + i] = static_cast<char>(bytes[offset + i] ^ 0xFF);
                        }
                        writeBytesChecked(stSl1, bytes);
                        ASSERT_TRUE(helical::validateExistingSliceTiff(stSl1, 40, 40, OutputBitDepth::UInt16));
                    } else {
                        writeBytesChecked(extraTail, fx.externalDr80x48Bytes);
                    }
                });

            EXPECT_FALSE(ok) << "publishMeta=" << publishMeta << " faultMode=" << faultMode;
            EXPECT_EQ(residual, 0) << "publishMeta=" << publishMeta << " faultMode=" << faultMode;
            EXPECT_FALSE(QDir(stageDir).exists());
            for (int k = 0; k < 6; ++k) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                              QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                          prior6[static_cast<std::size_t>(k)])
                    << "publishMeta=" << publishMeta << " faultMode=" << faultMode << " k=" << k;
            }
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), priorMeta)
                << "publishMeta=" << publishMeta << " faultMode=" << faultMode;
            if (faultMode == 1) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(extraTail), fx.externalDr80x48Bytes)
                    << "publishMeta=" << publishMeta;
            }
        }
    }
}

TEST(CtReconStreaming, NonV1DefaultResumeAndFreshRejectOutOfRangeTailSlicesPreservingExternal) {
    // Review 6551237411 High #2: Default skipExistingSlabs=true MUST reject unauthorized out-of-range
    // same-prefix tail files (slice_00006.tiff) and preserve them untouched in ALL 3 timings:
    //   (0) Resume from partial [0..1] with slice_00006.tiff pre-existing before resume;
    //   (1) Resume from partial [0..1] with slice_00006.tiff dropped during slab 2 progress callback;
    //   (2) Fresh run (empty dir, skipExistingSlabs=true) with slice_00006.tiff dropped during slab 1 callback.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsRes = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);

    for (int tc = 0; tc < 3; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);

        QByteArray orig0, orig1, origMeta;
        if (tc < 2) {
            std::atomic<bool> cancelS1{false};
            auto cancelCb = [&](const BatchQueueProgress &bp) {
                if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                    cancelS1.store(true);
                }
            };
            ASSERT_TRUE(runReconBatchQueue({item0}, optsRes, &cancelS1, nullptr, cancelCb, nullptr).canceled);
            orig0 = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff")));
            orig1 = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00001.tiff")));
            origMeta = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json")));
            ASSERT_FALSE(orig0.isEmpty() || orig1.isEmpty() || origMeta.isEmpty());
        }

        const QString tail6 = QDir(out0.path()).filePath(QStringLiteral("slice_00006.tiff"));
        bool dropped = (tc == 0);
        if (tc == 0) {
            writeBytesChecked(tail6, fx.externalDr80x48Bytes);
        }
        auto progCb = [&](const BatchQueueProgress &bp) {
            const int triggerSlab = (tc == 1) ? 2 : 1;
            if (!dropped && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing &&
                bp.itemProgress.completedSlabs >= triggerSlab) {
                writeBytesChecked(tail6, fx.externalDr80x48Bytes);
                dropped = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, optsRes, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(dropped) << "tc=" << tc;
        EXPECT_EQ(sum.failedItems, 1) << "tc=" << tc;
        EXPECT_EQ(sum.completedItems, 1) << "tc=" << tc;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(tail6), fx.externalDr80x48Bytes) << "tc=" << tc;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());
        if (tc < 2) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff"))), orig0);
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("slice_00001.tiff"))), orig1);
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))), origMeta);
            for (int k = 2; k <= 5; ++k) {
                EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
            }
        } else {
            for (int k = 0; k <= 5; ++k) {
                EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
            }
            EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))));
        }
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
    }
}

TEST(CtReconStreaming, NonV1ResumeZeroByteSliceRecoveryAndMidRunSwapMatrix) {
    // Review 6551237411 Medium #3:
    //   After full 6-slice export, verify resume recovery controls for registered slice_00000.tiff:
    //     (0) Truncated to 0 bytes before start -> repairs slab 0 cleanly (written=2, skipped=4)!
    //     (1) Truncated to 1 byte before start  -> repairs slab 0 cleanly (written=2, skipped=4)!
    //     (2) Deleted (missing) before start    -> repairs slab 0 cleanly (written=2, skipped=4)!
    //     (3) Truncated to 0 bytes before start, then replaced mid-run with 80x48 external DR ->
    //         publish FAILS, external DR preserved byte-for-byte, 1..5 + meta intact, sibling completes 6/6!
    //   Also confirm OfflineSlabLedger::computeSliceFileRecord STILL strictly rejects 0-byte files.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsRes = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);

    for (int tc = 0; tc < 4; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);

        ASSERT_EQ(runReconBatchQueue({item0}, optsRes).completedItems, 1);
        std::vector<QByteArray> orig6(6);
        for (int k = 0; k < 6; ++k) {
            orig6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
            ASSERT_FALSE(orig6[static_cast<std::size_t>(k)].isEmpty());
        }
        const QString s0Path = QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff"));
        const QString metaPath = QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray origMeta = PlainPublishTestFixture::readFileBytes(metaPath);

        if (tc == 0 || tc == 3) {
            QFile truncF(s0Path);
            ASSERT_TRUE(truncF.open(QIODevice::WriteOnly | QIODevice::Truncate));
            truncF.close();
            ASSERT_EQ(QFileInfo(s0Path).size(), 0);
            if (tc == 0) {
                helical::CommittedSliceRecord rec;
                QString recErr;
                EXPECT_FALSE(helical::computeSliceFileRecord(s0Path, &rec, &recErr));
            }
        } else if (tc == 1) {
            writeBytesChecked(s0Path, QByteArray(1, '\x42'));
            ASSERT_EQ(QFileInfo(s0Path).size(), 1);
        } else {
            ASSERT_TRUE(QFile::remove(s0Path));
        }

        bool swappedMid = (tc != 3);
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (tc == 3 && !swappedMid && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                ASSERT_TRUE(QFile::remove(s0Path));
                writeBytesChecked(s0Path, fx.externalDr80x48Bytes);
                swappedMid = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, optsRes, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(swappedMid) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());

        if (tc < 3) {
            EXPECT_EQ(sum.completedItems, 2) << "tc=" << tc << " err=" << sum.items[0].errorText.toStdString();
            EXPECT_EQ(sum.items[0].slicesWritten, 2) << "tc=" << tc;
            EXPECT_EQ(sum.items[0].slicesSkipped, 4) << "tc=" << tc;
            for (int k = 0; k < 6; ++k) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                              QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                          orig6[static_cast<std::size_t>(k)])
                    << "tc=" << tc << " k=" << k;
            }
        } else {
            EXPECT_EQ(sum.failedItems, 1);
            EXPECT_EQ(sum.completedItems, 1);
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s0Path), fx.externalDr80x48Bytes);
            for (int k = 1; k < 6; ++k) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                              QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                          orig6[static_cast<std::size_t>(k)])
                    << "k=" << k;
            }
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), origMeta);
        }
    }
}

TEST(CtReconStreaming, NonV1ForeignValidMetadataSwapRejectedBeforePublishAndBeforePhase1) {
    // Review 6551568802 Blocker #1:
    //   Swapping staged recon_metadata.json with another VALID job's unmodified JSON (B1: 4 slices;
    //   B2: 6 slices width 34) MUST fail and preserve prior volume A byte-for-byte (residual=0) under BOTH:
    //     - timing=0: swapped AFTER validateStagedOutputsBeforePublish & BEFORE publishStagedResultSetTransactionally;
    //     - timing=1: swapped INSIDE beforePhase1Hook;
    //   AND under BOTH withAnchor=false (pure expectedLedger + dimensions spec) and withAnchor=true!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto optsSeed = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);
    const ReconRoiBox roi4{-20.0, 20.0, -20.0, 20.0, -2.0, 2.0};   // 40x40x4
    const ReconRoiBox roi34{-17.0, 17.0, -17.0, 17.0, -3.0, 3.0};  // 34x34x6

    QTemporaryDir donorA, donorB4, donorB34;
    ASSERT_TRUE(donorA.isValid() && donorB4.isValid() && donorB34.isValid());
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirSib, donorA.path(), fx.roi6)}, optsSeed).completedItems, 1);
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, donorB4.path(), roi4)}, optsSeed).completedItems, 1);
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, donorB34.path(), roi34)}, optsSeed).completedItems, 1);
    const QByteArray foreignB4Meta = PlainPublishTestFixture::readFileBytes(
        QDir(donorB4.path()).filePath(QStringLiteral("recon_metadata.json")));
    const QByteArray foreignB34Meta = PlainPublishTestFixture::readFileBytes(
        QDir(donorB34.path()).filePath(QStringLiteral("recon_metadata.json")));
    ASSERT_FALSE(foreignB4Meta.isEmpty() || foreignB34Meta.isEmpty());

    for (int foreignKind = 0; foreignKind < 2; ++foreignKind) {
        const QByteArray &foreignMeta = (foreignKind == 0) ? foreignB4Meta : foreignB34Meta;
        for (int timing = 0; timing < 2; ++timing) {
            for (const bool withAnchor : {false, true}) {
                QTemporaryDir outDir;
                ASSERT_TRUE(outDir.isValid());
                ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, outDir.path(), fx.roi6)}, optsSeed).completedItems, 1);

                std::vector<QByteArray> prior6(6);
                for (int k = 0; k < 6; ++k) {
                    prior6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                        QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
                    ASSERT_FALSE(prior6[static_cast<std::size_t>(k)].isEmpty());
                }
                const QString metaPath = QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"));
                const QByteArray priorMeta = PlainPublishTestFixture::readFileBytes(metaPath);

                const QString stageDir = QDir(outDir.path()).filePath(QStringLiteral(".ctstudio_stage_foreign_meta"));
                ASSERT_TRUE(QDir().mkpath(stageDir));
                for (int k = 0; k < 6; ++k) {
                    const QString name = QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'));
                    ASSERT_TRUE(QFile::copy(QDir(donorA.path()).filePath(name), QDir(stageDir).filePath(name)));
                }
                const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
                ASSERT_TRUE(QFile::copy(QDir(donorA.path()).filePath(QStringLiteral("recon_metadata.json")), stageMeta));

                detail::ResumeTargetSnapshot snap;
                bool canceled = false;
                QString err;
                ASSERT_TRUE(detail::captureStartupTargetSnapshot(
                    outDir.path(), QStringLiteral("slice_"), 40, 40, 6, OutputBitDepth::UInt16,
                    /*skipExistingSlabs=*/false, nullptr, &snap, &canceled, &err))
                    << err.toStdString();

                helical::OfflineSlabLedger stagedLedger;
                std::vector<int> reqIndices;
                detail::StagedMetadataAnchor anchor;
                ASSERT_TRUE(detail::validateStagedOutputsBeforePublish(
                    stageDir, QStringLiteral("slice_"), /*resOk=*/true, 40, 40, 6, OutputBitDepth::UInt16,
                    nullptr, &stagedLedger, &reqIndices, &canceled, &err, withAnchor ? &anchor : nullptr))
                    << err.toStdString();

                std::vector<detail::CommitEntry> commitList;
                std::vector<detail::EvictEntry> staleEvictions;
                ASSERT_TRUE(detail::buildPublishPlanBeforeCommit(
                    outDir.path(), stageDir, QStringLiteral("slice_"), 6,
                    /*skipExistingSlabs=*/false, /*publishMetadata=*/true, snap, stagedLedger, reqIndices,
                    &commitList, &staleEvictions, &err))
                    << err.toStdString();

                detail::PublishFinalVerifySpec finalSpec;
                finalSpec.enabled = true;
                finalSpec.filePrefix = QStringLiteral("slice_");
                finalSpec.expectedNx = 40;
                finalSpec.expectedNy = 40;
                finalSpec.expectedNz = 6;
                finalSpec.expectedBitDepth = OutputBitDepth::UInt16;
                finalSpec.allowedIndices.insert(reqIndices.begin(), reqIndices.end());
                finalSpec.expectedLedger = stagedLedger;
                if (withAnchor) finalSpec.metaAnchor = anchor;

                if (timing == 0) {
                    writeBytesChecked(stageMeta, foreignMeta);
                }
                QString pubMeta, pubErr;
                int residual = -1;
                const bool ok = detail::publishStagedResultSetTransactionally(
                    stageDir, outDir.path(), commitList, staleEvictions, /*publishMetadata=*/true,
                    &pubMeta, &pubErr, &residual, finalSpec, [&]() {
                        if (timing == 1) {
                            writeBytesChecked(stageMeta, foreignMeta);
                        }
                    });

                EXPECT_FALSE(ok) << "foreignKind=" << foreignKind << " timing=" << timing << " anchor=" << withAnchor;
                EXPECT_EQ(residual, 0) << "foreignKind=" << foreignKind << " timing=" << timing;
                EXPECT_FALSE(QDir(stageDir).exists());
                for (int k = 0; k < 6; ++k) {
                    EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                                  QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                              prior6[static_cast<std::size_t>(k)])
                        << "foreignKind=" << foreignKind << " timing=" << timing << " k=" << k;
                }
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaPath), priorMeta)
                    << "foreignKind=" << foreignKind << " timing=" << timing;
            }
        }
    }
}

TEST(CtReconStreaming, NonV1NonCanonicalZeroPaddedSliceNamesRejectedAndUnregisteredCopyPreserved) {
    // Review 6551568802 High #2:
    //   (0..3) Non-canonical extra-zero-padded external DR `slice_000001.tiff` MUST be rejected & preserved
    //          (never mixed into output!) across: resume-before, resume-mid, fresh-mid, and overwrite-before;
    //          sibling row completes 6/6 in all cases.
    //   (4) Shrink-Z (6 -> 4) reverse check: copying prior `slice_00005.tiff` verbatim to unregistered
    //       `slice_000005.tiff` (identical content/SHA-256!) MUST reject overwrite and preserve BOTH files!
    //   (5) Direct enumerator check: valid 6-digit `slice_100000.tiff` is canonical, while `slice_0100000.tiff`,
    //       `slice_000001.tiff`, and `slice_01.tiff` are all flagged non-canonical.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const ReconRoiBox roi4{-20.0, 20.0, -20.0, 20.0, -2.0, 2.0};
    const auto optsRes = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);
    const auto optsOv = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    // (0..3) slice_000001.tiff in resume-before, resume-mid, fresh-mid, overwrite-before
    for (int tc = 0; tc < 4; ++tc) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);

        std::vector<QByteArray> origSlices;
        QByteArray origMeta;
        if (tc == 0 || tc == 1) {
            std::atomic<bool> cancelS1{false};
            auto cancelCb = [&](const BatchQueueProgress &bp) {
                if (bp.itemState == BatchQueueItemState::Reconstructing && bp.itemProgress.completedSlabs >= 1) {
                    cancelS1.store(true);
                }
            };
            ASSERT_TRUE(runReconBatchQueue({item0}, optsRes, &cancelS1, nullptr, cancelCb, nullptr).canceled);
            for (int k = 0; k < 2; ++k) {
                origSlices.push_back(PlainPublishTestFixture::readFileBytes(
                    QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
            }
            origMeta = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json")));
        } else if (tc == 3) {
            ASSERT_EQ(runReconBatchQueue({item0}, optsOv).completedItems, 1);
            for (int k = 0; k < 6; ++k) {
                origSlices.push_back(PlainPublishTestFixture::readFileBytes(
                    QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
            }
            origMeta = PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json")));
        }

        const QString dupNamePath = QDir(out0.path()).filePath(QStringLiteral("slice_000001.tiff"));
        bool injected = (tc == 0 || tc == 3);
        if (injected) {
            writeBytesChecked(dupNamePath, fx.externalDr80x48Bytes);
        }
        auto progCb = [&](const BatchQueueProgress &bp) {
            const int triggerSlab = (tc == 1) ? 2 : 1;
            if (!injected && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing &&
                bp.itemProgress.completedSlabs >= triggerSlab) {
                writeBytesChecked(dupNamePath, fx.externalDr80x48Bytes);
                injected = true;
            }
        };
        const auto &activeOpts = (tc == 3) ? optsOv : optsRes;
        const BatchQueueSummary sum = runReconBatchQueue({item0, item1}, activeOpts, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(injected) << "tc=" << tc;
        EXPECT_EQ(sum.failedItems, 1) << "tc=" << tc;
        EXPECT_EQ(sum.completedItems, 1) << "tc=" << tc;
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(dupNamePath), fx.externalDr80x48Bytes) << "tc=" << tc;
        for (std::size_t k = 0; k < origSlices.size(); ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(out0.path()).filePath(QStringLiteral("slice_%1.tiff").arg(static_cast<int>(k), 5, 10, QLatin1Char('0')))),
                      origSlices[k])
                << "tc=" << tc << " k=" << k;
        }
        if (!origMeta.isEmpty()) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))), origMeta);
        } else {
            EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("slice_00000.tiff"))));
            EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))));
        }
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "tc=" << tc;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "tc=" << tc;
    }

    // (4) Shrink-Z 6 -> 4 reverse check: exact copy of slice_00005.tiff named slice_000005.tiff MUST NOT be deleted!
    {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, out0.path(), fx.roi6)}, optsOv).completedItems, 1);
        const QString s5Path = QDir(out0.path()).filePath(QStringLiteral("slice_00005.tiff"));
        const QString copy5Path = QDir(out0.path()).filePath(QStringLiteral("slice_000005.tiff"));
        const QByteArray s5Bytes = PlainPublishTestFixture::readFileBytes(s5Path);
        ASSERT_FALSE(s5Bytes.isEmpty());
        writeBytesChecked(copy5Path, s5Bytes);

        const BatchQueueSummary sum = runReconBatchQueue(
            {fx.makeItem(fx.scanDirA, out0.path(), roi4), fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6)}, optsOv);
        EXPECT_EQ(sum.failedItems, 1);
        EXPECT_EQ(sum.completedItems, 1);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s5Path), s5Bytes);
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(copy5Path), s5Bytes);
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed);
        EXPECT_EQ(sum.items[1].slicesWritten, 6);
    }

    // (5) Valid >=100000 canonical naming vs non-canonical leading-zero variants
    {
        QTemporaryDir dir;
        ASSERT_TRUE(dir.isValid());
        writeBytesChecked(QDir(dir.path()).filePath(QStringLiteral("slice_100000.tiff")), QByteArray("ok"));
        writeBytesChecked(QDir(dir.path()).filePath(QStringLiteral("slice_0100000.tiff")), QByteArray("bad1"));
        writeBytesChecked(QDir(dir.path()).filePath(QStringLiteral("slice_000001.tiff")), QByteArray("bad2"));
        writeBytesChecked(QDir(dir.path()).filePath(QStringLiteral("slice_01.tiff")), QByteArray("bad3"));

        std::vector<detail::SequenceFileEntry> entries;
        detail::enumeratePrefixSliceEntries(dir.path(), QStringLiteral("slice_"), &entries);
        ASSERT_EQ(entries.size(), 4u);
        for (const auto &e : entries) {
            if (e.entryName == QStringLiteral("slice_100000.tiff")) {
                EXPECT_TRUE(e.indexValid && e.isCanonicalName);
                EXPECT_EQ(e.index, 100000);
            } else {
                EXPECT_FALSE(e.isCanonicalName) << e.entryName.toStdString();
            }
        }
    }
}

TEST(CtReconStreaming, NonV1ResumeFullSkipStageSwapAndSamePixelForeignMetadataBlocked) {
    // Review 6551909629 Blocker:
    //   Swapping stageDir files BEFORE validateStagedOutputsBeforePublish (inside the final skipped-slab
    //   progress callback completedSlabs == 3) MUST be caught against the backend's authoritative in-memory
    //   executionProof so A is NEVER overwritten with B and A's next resume still skips all 6 slices cleanly:
    //     (1) Full swap: B exported with shifted X ROI [-17, 23] mm; during A's full-skip resume (completedSlabs=3),
    //         replace ALL 6 TIFFs + recon_metadata.json inside A's stageDir with B's valid files -> MUST fail,
    //         A's 6 TIFFs + JSON byte-for-byte intact, next A resume completes with written=0, skipped=6!
    //     (2) Same-ROI / identical-pixel foreign JSON swap: B exported from a distinct source directory containing
    //         identical projections & same [-20, 20] mm ROI; during A's full-skip resume (completedSlabs=3),
    //         replace ONLY stageDir/recon_metadata.json with B's JSON -> MUST fail, A's sourceDirectory /
    //         jobSignature / runGeneration byte-for-byte intact, next A resume completes with written=0, skipped=6!
    //     (3) Control: genuinely corrupting slice_00000.tiff before resume still repairs cleanly (written=2, skipped=4).
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const ReconRoiBox roiBShift{-17.0, 23.0, -20.0, 20.0, -3.0, 3.0}; // 40x40x6 shifted X
    const auto optsRes = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);
    const auto optsOv = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);

    // Prepare donor B1 (shifted ROI) and donor B2 (identical projections in distinct source dir fx.scanDirSib, same ROI)
    QTemporaryDir donorB1Out, donorB2Out;
    ASSERT_TRUE(donorB1Out.isValid() && donorB2Out.isValid());
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, donorB1Out.path(), roiBShift)}, optsOv).completedItems, 1);
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirSib, donorB2Out.path(), fx.roi6)}, optsOv).completedItems, 1);

    for (int mode = 0; mode < 2; ++mode) {
        QTemporaryDir outA, outSib;
        ASSERT_TRUE(outA.isValid() && outSib.isValid());
        const auto itemA = fx.makeItem(fx.scanDirA, outA.path(), fx.roi6);
        const auto itemSib = fx.makeItem(fx.scanDirSib, outSib.path(), fx.roi6);

        // Produce complete 6-slice A volume
        ASSERT_EQ(runReconBatchQueue({itemA}, optsRes).completedItems, 1);
        std::vector<QByteArray> origA(6);
        for (int k = 0; k < 6; ++k) {
            origA[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
                QDir(outA.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
            ASSERT_FALSE(origA[static_cast<std::size_t>(k)].isEmpty());
        }
        const QString metaAPath = QDir(outA.path()).filePath(QStringLiteral("recon_metadata.json"));
        const QByteArray origMetaA = PlainPublishTestFixture::readFileBytes(metaAPath);
        ASSERT_FALSE(origMetaA.isEmpty());

        bool swapped = false;
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (!swapped && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing &&
                bp.itemProgress.completedSlabs >= 3) {
                const QString stDir = PlainPublishTestFixture::findSingleStageDir(outA.path());
                ASSERT_FALSE(stDir.isEmpty());
                const QString donorDir = (mode == 0) ? donorB1Out.path() : donorB2Out.path();
                if (mode == 0) {
                    for (int k = 0; k < 6; ++k) {
                        const QString name = QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'));
                        writeBytesChecked(QDir(stDir).filePath(name),
                                          PlainPublishTestFixture::readFileBytes(QDir(donorDir).filePath(name)));
                    }
                }
                writeBytesChecked(
                    QDir(stDir).filePath(QStringLiteral("recon_metadata.json")),
                    PlainPublishTestFixture::readFileBytes(QDir(donorDir).filePath(QStringLiteral("recon_metadata.json"))));
                swapped = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue({itemA, itemSib}, optsRes, nullptr, nullptr, progCb, nullptr);
        EXPECT_TRUE(swapped) << "mode=" << mode;
        EXPECT_EQ(sum.failedItems, 1) << "mode=" << mode;
        EXPECT_EQ(sum.completedItems, 1) << "mode=" << mode;
        EXPECT_EQ(sum.items[0].state, BatchQueueItemState::Failed) << "mode=" << mode;
        EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed) << "mode=" << mode;
        EXPECT_EQ(sum.items[1].slicesWritten, 6) << "mode=" << mode;
        EXPECT_TRUE(QDir(outA.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outA.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      origA[static_cast<std::size_t>(k)])
                << "mode=" << mode << " k=" << k;
        }
        EXPECT_EQ(PlainPublishTestFixture::readFileBytes(metaAPath), origMetaA) << "mode=" << mode;

        // Follow-up clean resume with A's original params MUST still skip all 6 cleanly!
        const BatchQueueSummary retrySum = runReconBatchQueue({itemA}, optsRes);
        EXPECT_EQ(retrySum.completedItems, 1) << "mode=" << mode << " err=" << retrySum.items[0].errorText.toStdString();
        EXPECT_EQ(retrySum.items[0].slicesWritten, 0) << "mode=" << mode;
        EXPECT_EQ(retrySum.items[0].slicesSkipped, 6) << "mode=" << mode;

        // Control on mode==0: genuine pre-start damage to slice_00000.tiff MUST still repair cleanly (written=2, skipped=4)!
        if (mode == 0) {
            const QString s0Path = QDir(outA.path()).filePath(QStringLiteral("slice_00000.tiff"));
            QByteArray bad = origA[0];
            bad[bad.size() - 1] = static_cast<char>(bad[bad.size() - 1] ^ 0xA5);
            bad.chop(12);
            writeBytesChecked(s0Path, bad);

            const BatchQueueSummary repairSum = runReconBatchQueue({itemA}, optsRes);
            EXPECT_EQ(repairSum.completedItems, 1) << repairSum.items[0].errorText.toStdString();
            EXPECT_EQ(repairSum.items[0].slicesWritten, 2);
            EXPECT_EQ(repairSum.items[0].slicesSkipped, 4);
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(s0Path), origA[0]);
        }
    }
}

TEST(CtReconStreaming, NonV1MidSlabCancelPreservesFirstSlabAndResumesCleanlyForBothMetadataOptions) {
    // Review 6552525841 P1:
    //   Canceling deterministically inside slab 2's projection read loop (via sync hook, NO sleep timers!)
    //   MUST flush pending async slab-0 write + commit ledger + populate executionProof before returning
    //   canceled, preserving [0..1] + recon_metadata.json under BOTH writeMetadataJson=false and true!
    //   Resuming MUST write 4 and skip 2, producing 6 final slices pixel-for-pixel identical to an
    //   uninterrupted reference run, while still rejecting true I/O errors (not masked as canceled)
    //   and still rejecting stage-swap attacks on subsequent full-skip resume!
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    struct HookResetGuard {
        ~HookResetGuard() { detail::setLeapBatchProjectionLoopHookForTest({}); }
    } hookGuard;

    // 1. Build uninterrupted 6-slice baseline for exact byte/pixel parity comparison
    QTemporaryDir refOut;
    ASSERT_TRUE(refOut.isValid());
    const auto refOpts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/false, /*writeMeta=*/true, 2);
    ASSERT_EQ(runReconBatchQueue({fx.makeItem(fx.scanDirA, refOut.path(), fx.roi6)}, refOpts).completedItems, 1);
    std::vector<QByteArray> refSlices(6);
    for (int k = 0; k < 6; ++k) {
        refSlices[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
            QDir(refOut.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        ASSERT_FALSE(refSlices[static_cast<std::size_t>(k)].isEmpty());
    }

    // 2. Test BOTH writeMetadataJson=false and true across BOTH sync points inside slab 2's read loop:
    //    - syncPoint 0: before loop cancel check (slabIdx == 1, viewIdx == 5, beforeStreamNext == false)
    //    - syncPoint 1: before stream.next()    (slabIdx == 1, viewIdx == 0, beforeStreamNext == true)
    for (const bool writeMeta : {false, true}) {
        for (int syncPoint = 0; syncPoint < 2; ++syncPoint) {
            QTemporaryDir outDir;
            ASSERT_TRUE(outDir.isValid());
            const auto item = fx.makeItem(fx.scanDirA, outDir.path(), fx.roi6);
            const auto opts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, writeMeta, 2);

            std::atomic<bool> cancelFlag{false};
            std::atomic<bool> triggered{false};
            detail::setLeapBatchProjectionLoopHookForTest([&](int slabIdx, int viewIdx, bool beforeNext) {
                const bool match = (syncPoint == 0)
                                       ? (slabIdx == 1 && viewIdx == 5 && !beforeNext)
                                       : (slabIdx == 1 && viewIdx == 0 && beforeNext);
                if (match && !triggered.exchange(true)) {
                    cancelFlag.store(true);
                }
            });

            const BatchQueueSummary cancelSum = runReconBatchQueue({item}, opts, &cancelFlag);
            detail::setLeapBatchProjectionLoopHookForTest({});

            EXPECT_TRUE(triggered.load()) << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            EXPECT_TRUE(cancelSum.canceled) << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00000.tiff"))))
                << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00001.tiff"))))
                << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"))))
                << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            for (int k = 2; k < 6; ++k) {
                EXPECT_FALSE(QFileInfo::exists(
                    QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
            }
            EXPECT_TRUE(QDir(outDir.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());

            // Resume MUST write 4 and skip 2, and match uninterrupted 6-slice baseline byte-for-byte!
            const BatchQueueSummary resSum = runReconBatchQueue({item}, opts);
            EXPECT_EQ(resSum.completedItems, 1)
                << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint
                << " err=" << resSum.items[0].errorText.toStdString();
            EXPECT_EQ(resSum.items[0].slicesWritten, 4) << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            EXPECT_EQ(resSum.items[0].slicesSkipped, 2) << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint;
            for (int k = 0; k < 6; ++k) {
                EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                              QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                          refSlices[static_cast<std::size_t>(k)])
                    << "writeMeta=" << writeMeta << " syncPoint=" << syncPoint << " k=" << k;
            }
        }
    }

    // 3. True I/O error control: corrupting/removing a projection file during slab 2 without cancelFlag
    //    MUST fail (NOT return canceled!) and leave the empty output directory untouched.
    {
        QTemporaryDir badScanDir, outDir;
        ASSERT_TRUE(badScanDir.isValid() && outDir.isValid());
        ASSERT_TRUE(QDir(badScanDir.path()).mkpath(QStringLiteral("Projections")));
        ASSERT_TRUE(QFile::copy(QDir(fx.scanDirA).filePath(QStringLiteral("geometry.json")),
                                QDir(badScanDir.path()).filePath(QStringLiteral("geometry.json"))));
        const QDir srcProj(QDir(fx.scanDirA).filePath(QStringLiteral("Projections")));
        for (const QString &f : srcProj.entryList(QDir::Files | QDir::NoDotAndDotDot)) {
            ASSERT_TRUE(QFile::copy(srcProj.filePath(f), QDir(badScanDir.path()).filePath(QStringLiteral("Projections/") + f)));
        }

        const auto item = fx.makeItem(badScanDir.path(), outDir.path(), fx.roi6);
        const auto opts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);
        std::atomic<bool> corrupted{false};
        auto errProgCb = [&](const BatchQueueProgress &bp) {
            if (bp.itemState == BatchQueueItemState::Reconstructing &&
                bp.itemProgress.completedSlabs >= 1 && !corrupted.exchange(true)) {
                ASSERT_TRUE(QFile::remove(QDir(badScanDir.path()).filePath(QStringLiteral("Projections/P_0030.tif"))));
            }
        };
        const BatchQueueSummary errSum = runReconBatchQueue({item}, opts, nullptr, nullptr, errProgCb, nullptr);

        EXPECT_TRUE(corrupted.load());
        EXPECT_FALSE(errSum.canceled);
        EXPECT_EQ(errSum.failedItems, 1);
        EXPECT_EQ(errSum.completedItems, 0);
        EXPECT_TRUE(QDir(outDir.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"))));
    }
}

TEST(CtReconStreaming, NonV1HelicalMidSlabStreamInitAndReadCancelPreservesFirstSlab) {
    // Review 6553121265 P1:
    //   Helical NativeKatsevich via NativeHelicalBackend + reconstructNonV1VolumeWithIdentityGuard
    //   receiving cancelFlag right before slab 2 stream initialization (s==1, seq==-1) OR right
    //   before slab 2 stream.next() read wait (s==1, seq==1) MUST treat stream cancellation as clean
    //   cancellation (NOT setError/failed=true!), populate executionProof, preserve slab 0 [0..1] +
    //   recon_metadata.json, and resume cleanly (written=4, skipped=2) with byte-for-byte parity!
    //   Concurrent write/metadata failure MUST still take priority over cancelFlag.
    struct HelicalHookGuard {
        ~HelicalHookGuard() { helical::setHelicalSlabStreamHookForTest({}); }
    } hookGuard;

    QTemporaryDir scanDir;
    ASSERT_TRUE(scanDir.isValid());
    const int nFrames = 64, detW = 32, detH = 24;
    const float i0 = 40000.0f;
    std::vector<float> frameBuf(static_cast<std::size_t>(detW) * detH, i0);
    for (int f = 0; f < nFrames; ++f) {
        const double ang = 2.0 * kPi * (static_cast<double>(f) / 32.0);
        const double cx = 15.5 + 3.0 * std::cos(ang);
        const double cy = 11.5 + 2.0 * std::sin(ang);
        for (int r = 0; r < detH; ++r) {
            for (int c = 0; c < detW; ++c) {
                const double dx = c - cx, dy = r - cy;
                const double att = (dx * dx + dy * dy < 16.0) ? 0.35 : 0.0;
                frameBuf[static_cast<std::size_t>(r) * detW + c] = i0 * static_cast<float>(std::exp(-att));
            }
        }
        QFile rf(QDir(scanDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(f, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(rf.open(QIODevice::WriteOnly));
        ASSERT_EQ(rf.write(reinterpret_cast<const char *>(frameBuf.data()),
                           static_cast<qint64>(frameBuf.size() * sizeof(float))),
                  static_cast<qint64>(frameBuf.size() * sizeof(float)));
    }

    ReconGeometry geom;
    geom.modality = ReconModality::Helical;
    geom.rawHeaderBytes = 0;
    geom.rawPixelType = RawProjectionPixelType::Float32;
    geom.rawBigEndian = false;
    geom.sodMm = 100.0; geom.sddMm = 200.0;
    geom.pixelWidthMm = 1.0; geom.pixelHeightMm = 1.0;
    geom.voxelWidthMm = 0.5; geom.voxelHeightMm = 0.5;
    geom.detCols = detW; geom.detRows = detH;
    geom.totalFrames = nFrames;
    geom.projsPerTurn = 32; geom.turns = 2.0;
    geom.pitchMmPerTurn = 2.0;
    geom.uCorPx = 15.5; geom.vCenterPx = 11.5;
    geom.rotationDir = RotationDirection::Clockwise;
    geom.helicalDir = HelicalDirection::Upward;
    geom.verticalFlip = false;
    geom.rebinRows = 32; geom.tdSmooth = 1;

    ReconDatasetInfo info;
    info.valid = true;
    info.directory = scanDir.path();
    info.format = ProjectionFormat::RawBinary;
    info.inferredModality = ReconModality::Helical;
    info.detectedGeometry = geom;
    for (int f = 0; f < nFrames; ++f) {
        info.framePaths.push_back(QDir(scanDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(f, 4, 10, QLatin1Char('0'))));
    }

    const ReconRoiBox roi{-2.0, 2.0, -2.0, 2.0, -1.5, 1.5}; // 8x8x6 at 0.5 mm
    const std::vector<float> airField(static_cast<std::size_t>(detW) * detH, i0);
    const std::vector<float> darkField;
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    auto backend = createReconBackend(ReconModality::Helical, ReconBackendKind::NativeKatsevichCpu);
    ASSERT_NE(backend, nullptr);

    // 1. Clean 6-slice uninterrupted reference baseline
    QTemporaryDir refDir;
    ASSERT_TRUE(refDir.isValid());
    ReconExportOptions baseOpts;
    baseOpts.outputDir = refDir.path();
    baseOpts.bitDepth = OutputBitDepth::UInt16;
    baseOpts.autoEstimateWindow = false;
    baseOpts.floatMin = 0.0f;
    baseOpts.floatMax = 0.25f;
    baseOpts.skipExistingSlabs = true;
    baseOpts.writeMetadataJson = true;
    baseOpts.backend = ReconBackendKind::NativeKatsevichCpu;

    const SessionV1ExpectedIdentity nonV1Id{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};
    const ReconBatchResult refRes = reconstructNonV1VolumeWithIdentityGuard(
        *backend, scanDir.path(), info, geom, roi, darkField, airField, baseOpts,
        HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
    ASSERT_TRUE(refRes.ok) << refRes.errorText.toStdString();
    ASSERT_EQ(refRes.slicesWritten, 6);
    std::vector<QByteArray> ref6(6);
    for (int k = 0; k < 6; ++k) {
        ref6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
            QDir(refDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        ASSERT_FALSE(ref6[static_cast<std::size_t>(k)].isEmpty());
    }

    // 2. Test BOTH deterministic cancel sync points:
    //    syncPoint 0: slab 2 stream initialization (s == 1, frameSeqIdx == -1)
    //    syncPoint 1: slab 2 stream.next() read wait (s == 1, frameSeqIdx == 1)
    for (int syncPoint = 0; syncPoint < 2; ++syncPoint) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        ReconExportOptions opts = baseOpts;
        opts.outputDir = outDir.path();

        std::atomic<bool> cancelFlag{false};
        std::atomic<bool> triggered{false};
        helical::setHelicalSlabStreamHookForTest([&](int s, int seq) {
            const bool match = (syncPoint == 0) ? (s == 1 && seq == -1) : (s == 1 && seq == 1);
            if (match && !triggered.exchange(true)) {
                cancelFlag.store(true);
            }
        });

        const ReconBatchResult cRes = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), info, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, &cancelFlag, nullptr);
        helical::setHelicalSlabStreamHookForTest({});

        EXPECT_TRUE(triggered.load()) << "syncPoint=" << syncPoint;
        EXPECT_FALSE(cRes.ok) << "syncPoint=" << syncPoint;
        EXPECT_TRUE(cRes.canceled) << "syncPoint=" << syncPoint << " err=" << cRes.errorText.toStdString();
        EXPECT_TRUE(cRes.executionProof.valid) << "syncPoint=" << syncPoint;
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00000.tiff")))) << "syncPoint=" << syncPoint;
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00001.tiff")))) << "syncPoint=" << syncPoint;
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json")))) << "syncPoint=" << syncPoint;
        for (int k = 2; k < 6; ++k) {
            EXPECT_FALSE(QFileInfo::exists(
                QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
        }

        const ReconBatchResult rRes = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), info, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
        EXPECT_TRUE(rRes.ok) << "syncPoint=" << syncPoint << " err=" << rRes.errorText.toStdString();
        EXPECT_EQ(rRes.slicesWritten, 4) << "syncPoint=" << syncPoint;
        EXPECT_EQ(rRes.slicesSkipped, 2) << "syncPoint=" << syncPoint;
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      ref6[static_cast<std::size_t>(k)])
                << "syncPoint=" << syncPoint << " k=" << k;
        }
    }

    // 3. Concurrent write failure + cancel overlap MUST prioritize failure over cancellation
    {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        ReconExportOptions opts = baseOpts;
        opts.outputDir = outDir.path();
        std::atomic<bool> cancelFlag{false};
        std::atomic<bool> sabotaged{false};
        helical::setHelicalSlabStreamHookForTest([&](int s, int seq) {
            if (s == 1 && seq == -1 && !sabotaged.exchange(true)) {
                const QString stDir = PlainPublishTestFixture::findSingleStageDir(outDir.path());
                if (!stDir.isEmpty()) {
                    const QString stMeta = QDir(stDir).filePath(QStringLiteral("recon_metadata.json"));
                    QFile::remove(stMeta);
                    QDir().mkpath(stMeta);
                }
                cancelFlag.store(true);
            }
        });
        const ReconBatchResult fRes = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), info, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, &cancelFlag, nullptr);
        helical::setHelicalSlabStreamHookForTest({});

        EXPECT_TRUE(sabotaged.load());
        EXPECT_FALSE(fRes.ok);
        EXPECT_FALSE(fRes.canceled);
        EXPECT_TRUE(QDir(outDir.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"))));
    }
}

TEST(CtReconStreaming, NonV1BatchQueuePreservesWriteFailureEvenWhenCancelRequested) {
    // Review 6553121265 P2:
    //   When async metadata commit fails during row 0 (staged recon_metadata.json replaced by a directory
    //   at slab 1 callback), ReconBatchQueue MUST report row 0 as Failed (failedItems=1) with the real
    //   metadata error BOTH without cancelFlag AND when cancelFlag is concurrently set! When cancelFlag
    //   is set, subsequent rows are cleanly canceled, and row 0's output directory publishes ZERO files.
    PlainPublishTestFixture fx;
    ASSERT_TRUE(fx.init());
    const auto opts = PlainPublishTestFixture::makeOpts(/*skipExisting=*/true, /*writeMeta=*/true, 2);

    for (const bool withCancel : {false, true}) {
        QTemporaryDir out0, out1;
        ASSERT_TRUE(out0.isValid() && out1.isValid());
        const auto item0 = fx.makeItem(fx.scanDirA, out0.path(), fx.roi6);
        const auto item1 = fx.makeItem(fx.scanDirSib, out1.path(), fx.roi6);

        std::atomic<bool> cancelFlag{false};
        bool injected = false;
        auto progCb = [&](const BatchQueueProgress &bp) {
            if (!injected && bp.currentIndex == 0 &&
                bp.itemState == BatchQueueItemState::Reconstructing &&
                bp.itemProgress.completedSlabs >= 1) {
                const QString stDir = PlainPublishTestFixture::findSingleStageDir(out0.path());
                ASSERT_FALSE(stDir.isEmpty());
                const QString stMeta = QDir(stDir).filePath(QStringLiteral("recon_metadata.json"));
                ASSERT_TRUE(QFileInfo::exists(stMeta));
                ASSERT_TRUE(QFile::rename(stMeta, QDir(stDir).filePath(QStringLiteral("recon_metadata.moved"))));
                ASSERT_TRUE(QDir().mkpath(stMeta));
                if (withCancel) {
                    cancelFlag.store(true);
                }
                injected = true;
            }
        };

        const BatchQueueSummary sum = runReconBatchQueue(
            {item0, item1}, opts, withCancel ? &cancelFlag : nullptr, nullptr, progCb, nullptr);

        EXPECT_TRUE(injected) << "withCancel=" << withCancel;
        EXPECT_EQ(sum.failedItems, 1) << "withCancel=" << withCancel;
        EXPECT_EQ(sum.items[0].state, BatchQueueItemState::Failed) << "withCancel=" << withCancel;
        EXPECT_TRUE(sum.items[0].errorText.contains(QStringLiteral("metadata"), Qt::CaseInsensitive))
            << "withCancel=" << withCancel << " err=" << sum.items[0].errorText.toStdString();
        EXPECT_FALSE(sum.items[0].errorText.startsWith(QStringLiteral("Canceled")))
            << "withCancel=" << withCancel << " err=" << sum.items[0].errorText.toStdString();
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(out0.path()).filePath(QStringLiteral("recon_metadata.json"))));
        EXPECT_TRUE(QDir(out0.path()).entryList({QStringLiteral(".ctstudio_stage_*")}, QDir::Dirs | QDir::Hidden).isEmpty());

        if (withCancel) {
            EXPECT_TRUE(sum.canceled);
            EXPECT_EQ(sum.completedItems, 0);
            EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Canceled);
        } else {
            EXPECT_FALSE(sum.canceled);
            EXPECT_EQ(sum.completedItems, 1);
            EXPECT_EQ(sum.items[1].state, BatchQueueItemState::Completed);
            EXPECT_EQ(sum.items[1].slicesWritten, 6);
        }
    }
}

TEST(CtReconStreaming, ParallelProjectionStreamCancelWhileConsumerWaitingNeverDeadlocksAndPreservesIoError) {
    // Review 6553367008 P1:
    //   Deterministically forces the consumer into cvCons.wait BEFORE cancelFlag flips and reader
    //   workers observe cancelFlag and exit. Verifies:
    //   1) First-frame cancel (next(0)) with 1 and 2 reader threads returns promptly with outCanceled=true.
    //   2) Post-window-exhaustion cancel (window=1 -> consume 0 -> wait on next(1); window=2 -> consume
    //      0..1 -> wait on next(2)) returns promptly with outCanceled=true and joins all workers.
    //   3) Real I/O error on an already-ready frame is preserved (outCanceled=false, real error text)
    //      even when cancelFlag flips concurrently and workers exit.
    //   4) End-to-end Helical non-v1 slab 2 cancel while consumer is parked inside stream.next(0) and
    //      stream.next(1) returns within timeout, leaves zero staging leftovers, preserves slab 1
    //      [0..1], and resumes 4 written / 2 skipped with byte-for-byte parity.
    QTemporaryDir scanDir;
    ASSERT_TRUE(scanDir.isValid());
    constexpr int detW = 32;
    constexpr int detH = 24;
    constexpr int nFrames = 64;
    constexpr float i0 = 40000.0f;
    std::vector<float> frameBuf(static_cast<std::size_t>(detW) * detH, i0);
    for (int f = 0; f < nFrames; ++f) {
        const double ang = 2.0 * 3.141592653589793 * static_cast<double>(f) / 32.0;
        const int cx = detW / 2 + static_cast<int>(std::lround(4.0 * std::cos(ang)));
        const int cy = detH / 2 + static_cast<int>(std::lround(2.0 * std::sin(ang)));
        std::fill(frameBuf.begin(), frameBuf.end(), i0);
        for (int r = std::max(0, cy - 3); r <= std::min(detH - 1, cy + 3); ++r) {
            for (int c = std::max(0, cx - 3); c <= std::min(detW - 1, cx + 3); ++c) {
                frameBuf[static_cast<std::size_t>(r) * detW + static_cast<std::size_t>(c)] = i0 * 0.55f;
            }
        }
        QFile pf(QDir(scanDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(f, 4, 10, QLatin1Char('0'))));
        ASSERT_TRUE(pf.open(QIODevice::WriteOnly));
        ASSERT_EQ(pf.write(reinterpret_cast<const char *>(frameBuf.data()),
                           static_cast<qint64>(frameBuf.size() * sizeof(float))),
                  static_cast<qint64>(frameBuf.size() * sizeof(float)));
    }

    ReconGeometry geom;
    geom.modality = ReconModality::Helical;
    geom.rawHeaderBytes = 0;
    geom.rawPixelType = RawProjectionPixelType::Float32;
    geom.rawBigEndian = false;
    geom.sodMm = 100.0; geom.sddMm = 200.0;
    geom.pixelWidthMm = 1.0; geom.pixelHeightMm = 1.0;
    geom.voxelWidthMm = 0.5; geom.voxelHeightMm = 0.5;
    geom.detCols = detW; geom.detRows = detH;
    geom.totalFrames = nFrames;
    geom.projsPerTurn = 32; geom.turns = 2.0;
    geom.pitchMmPerTurn = 2.0;
    geom.uCorPx = 15.5; geom.vCenterPx = 11.5;
    geom.rotationDir = RotationDirection::Clockwise;
    geom.helicalDir = HelicalDirection::Upward;
    geom.verticalFlip = false;
    geom.rebinRows = 32; geom.tdSmooth = 1;

    ReconDatasetInfo info;
    info.valid = true;
    info.directory = scanDir.path();
    info.format = ProjectionFormat::RawBinary;
    info.inferredModality = ReconModality::Helical;
    info.detectedGeometry = geom;
    for (int f = 0; f < nFrames; ++f) {
        info.framePaths.push_back(QDir(scanDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(f, 4, 10, QLatin1Char('0'))));
    }
    const auto hInfo = info.toHelicalScanInfo();
    const auto hParams = geom.toHelicalParams();

    // Part 1 & 2: Direct ParallelProjectionStream deterministic wait-before-cancel matrix
    struct DirectCase {
        int readers;
        int window;
        std::size_t targetSeq;
        int rounds;
    };
    const std::vector<DirectCase> directCases = {
        {1, 2, 0, 8}, // 1 reader, first frame next(0)
        {2, 2, 0, 8}, // 2 readers, first frame next(0)
        {1, 1, 1, 8}, // window=1 exhausted after consuming 0 -> wait on next(1)
        {2, 2, 2, 8}, // window=2 exhausted after consuming 0..1 -> wait on next(2)
    };
    for (const auto &tc : directCases) {
        for (int round = 0; round < tc.rounds; ++round) {
            helical::clearProjectionMemoryCache();
            std::atomic<bool> cancelFlag{false};
            std::mutex syncMu;
            std::condition_variable syncCv;
            bool consumerWaiting = false;
            bool workerReleased = false;
            bool abortedWait = false;

            helical::ParallelProjectionStreamTestHooks hooks;
            hooks.onConsumerWaiting = [&](std::size_t seqIdx) {
                if (seqIdx != tc.targetSeq) return;
                {
                    std::lock_guard<std::mutex> lk(syncMu);
                    consumerWaiting = true;
                }
                syncCv.notify_all();
            };
            hooks.onWorkerBeforeDispatchCheck = [&](std::size_t pendingNext) {
                if (pendingNext < tc.targetSeq) return;
                std::unique_lock<std::mutex> lk(syncMu);
                syncCv.wait_for(lk, std::chrono::seconds(5), [&]() { return consumerWaiting || abortedWait; });
                if (consumerWaiting) {
                    cancelFlag.store(true);
                    workerReleased = true;
                }
            };
            helical::setParallelProjectionStreamTestHooksForTest(hooks);

            std::vector<int> views = {0, 1, 2, 3, 4, 5};
            auto fut = std::async(std::launch::async, [&]() -> std::pair<bool, bool> {
                helical::ParallelProjectionStream stream(
                    hInfo, hParams, views, 1, HardwareProfile::CpuOnly, /*populateCache=*/false,
                    &cancelFlag, /*forceExactFloat32Cache=*/true, 0, tc.readers, tc.window);
                for (std::size_t s = 0; s < tc.targetSeq; ++s) {
                    std::shared_ptr<const std::vector<float>> f;
                    QString err;
                    bool canceled = false;
                    if (!stream.next(s, &f, &err, &canceled) || !f) return {false, false};
                }
                std::shared_ptr<const std::vector<float>> f;
                QString err;
                bool canceled = false;
                const bool ok = stream.next(tc.targetSeq, &f, &err, &canceled);
                return {ok, canceled};
            });

            const auto status = fut.wait_for(std::chrono::seconds(5));
            if (status != std::future_status::ready) {
                {
                    std::lock_guard<std::mutex> lk(syncMu);
                    abortedWait = true;
                }
                cancelFlag.store(true);
                syncCv.notify_all();
            }
            helical::setParallelProjectionStreamTestHooksForTest({});
            ASSERT_EQ(status, std::future_status::ready)
                << "Deadlock on readers=" << tc.readers << " window=" << tc.window
                << " targetSeq=" << tc.targetSeq << " round=" << round;
            const auto [ok, canceled] = fut.get();
            EXPECT_FALSE(ok);
            EXPECT_TRUE(canceled);
            EXPECT_TRUE(consumerWaiting);
            EXPECT_TRUE(workerReleased);
        }
    }

    // Part 3: Already-ready frame with real I/O error MUST NOT be masked by concurrent cancelFlag
    {
        QTemporaryDir badDir;
        ASSERT_TRUE(badDir.isValid());
        ReconDatasetInfo badInfo = info;
        badInfo.directory = badDir.path();
        badInfo.framePaths.clear();
        // Frame 0 is intentionally missing (real I/O error), frames 1..3 are valid
        badInfo.framePaths.push_back(QDir(badDir.path()).filePath(QStringLiteral("missing_0000.raw")));
        for (int f = 1; f < 4; ++f) {
            const QString dst = QDir(badDir.path()).filePath(QStringLiteral("proj_%1.raw").arg(f, 4, 10, QLatin1Char('0')));
            ASSERT_TRUE(QFile::copy(info.framePaths[f], dst));
            badInfo.framePaths.push_back(dst);
        }
        helical::clearProjectionMemoryCache();
        std::atomic<bool> cancelFlag{false};
        std::mutex syncMu;
        std::condition_variable syncCv;
        bool frame0ReadyObserved = false;
        // Let worker 1 fail loading frame 0; hold dispatch of frame 1 briefly until cancel flips
        helical::ParallelProjectionStreamTestHooks hooks;
        hooks.onWorkerBeforeDispatchCheck = [&](std::size_t pendingNext) {
            if (pendingNext >= 1) {
                std::unique_lock<std::mutex> lk(syncMu);
                syncCv.wait_for(lk, std::chrono::seconds(2), [&]() { return frame0ReadyObserved; });
            }
        };
        helical::setParallelProjectionStreamTestHooksForTest(hooks);
        {
            helical::ParallelProjectionStream stream(
                badInfo.toHelicalScanInfo(), hParams, {0, 1, 2, 3}, 1, HardwareProfile::CpuOnly,
                /*populateCache=*/false, &cancelFlag, /*forceExactFloat32Cache=*/true, 0, 2, 2);
            // Wait until frame 0 finishes loading (will fail with real I/O error) then set cancelFlag
            // before/as we read next(0) so worker 2 exits due to cancel while slot 0 is already ready.
            std::shared_ptr<const std::vector<float>> f;
            QString err;
            bool canceled = false;
            const bool ok = stream.next(0, &f, &err, &canceled);
            cancelFlag.store(true);
            {
                std::lock_guard<std::mutex> lk(syncMu);
                frame0ReadyObserved = true;
            }
            syncCv.notify_all();
            EXPECT_FALSE(ok);
            EXPECT_FALSE(canceled) << "err=" << err.toStdString();
            EXPECT_FALSE(err.isEmpty());
            EXPECT_NE(err, QStringLiteral("Canceled"));
        }
        // Also verify when cancelFlag is ALREADY true before calling next(0) on an already-ready failed slot
        helical::setParallelProjectionStreamTestHooksForTest({});
        {
            std::atomic<bool> preCancel{false};
            helical::ParallelProjectionStream stream(
                badInfo.toHelicalScanInfo(), hParams, {0}, 1, HardwareProfile::CpuOnly,
                /*populateCache=*/false, &preCancel, /*forceExactFloat32Cache=*/true, 0, 1, 1);
            // Give the single worker enough synchronization: consume fails only once slot 0 is ready
            // (with cancelFlag=false during load), or even simpler: use onWorkerBeforeDispatchCheck on a
            // 2-frame stream where frame 0 has finished by the time worker loops to frame 1!
            std::shared_ptr<const std::vector<float>> f;
            QString err;
            bool canceled = false;
            const bool ok = stream.next(0, &f, &err, &canceled);
            EXPECT_FALSE(ok);
            EXPECT_FALSE(canceled);
            EXPECT_NE(err, QStringLiteral("Canceled"));
        }
        {
            std::atomic<bool> preCancel{false};
            std::mutex readyMu;
            std::condition_variable readyCv;
            bool slot0Done = false;
            helical::ParallelProjectionStreamTestHooks h2;
            h2.onWorkerBeforeDispatchCheck = [&](std::size_t pendingNext) {
                if (pendingNext == 1) {
                    // Single worker reached dispatch 1 => slot 0 is ALREADY populated with ready=true, ok=false!
                    preCancel.store(true);
                    {
                        std::lock_guard<std::mutex> lk(readyMu);
                        slot0Done = true;
                    }
                    readyCv.notify_all();
                }
            };
            helical::setParallelProjectionStreamTestHooksForTest(h2);
            helical::ParallelProjectionStream stream(
                badInfo.toHelicalScanInfo(), hParams, {0, 1}, 1, HardwareProfile::CpuOnly,
                /*populateCache=*/false, &preCancel, /*forceExactFloat32Cache=*/true, 0, 1, 2);
            {
                std::unique_lock<std::mutex> lk(readyMu);
                ASSERT_TRUE(readyCv.wait_for(lk, std::chrono::seconds(5), [&]() { return slot0Done; }));
            }
            helical::setParallelProjectionStreamTestHooksForTest({});
            ASSERT_TRUE(preCancel.load());
            std::shared_ptr<const std::vector<float>> f;
            QString err;
            bool canceled = false;
            const bool ok = stream.next(0, &f, &err, &canceled);
            EXPECT_FALSE(ok);
            EXPECT_FALSE(canceled) << "Real I/O error on ready slot 0 must not be masked by cancelFlag";
            EXPECT_FALSE(err.isEmpty());
            EXPECT_NE(err, QStringLiteral("Canceled"));
        }
    }

    // Part 4: End-to-end Helical non-v1 slab 2 cancel while consumer is parked inside stream.next()
    const ReconRoiBox roi{-2.0, 2.0, -2.0, 2.0, -1.5, 1.5}; // 8x8x6 at 0.5 mm
    const std::vector<float> airField(static_cast<std::size_t>(detW) * detH, i0);
    const std::vector<float> darkField;
    auto backend = createReconBackend(ReconModality::Helical, ReconBackendKind::NativeKatsevichCpu);
    ASSERT_NE(backend, nullptr);
    const SessionV1ExpectedIdentity nonV1Id{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};

    QTemporaryDir refDir;
    ASSERT_TRUE(refDir.isValid());
    ReconExportOptions baseOpts;
    baseOpts.outputDir = refDir.path();
    baseOpts.bitDepth = OutputBitDepth::UInt16;
    baseOpts.autoEstimateWindow = false;
    baseOpts.floatMin = 0.0f;
    baseOpts.floatMax = 0.25f;
    baseOpts.skipExistingSlabs = true;
    baseOpts.writeMetadataJson = true;
    baseOpts.backend = ReconBackendKind::NativeKatsevichCpu;

    HardwareOverrides refOv;
    refOv.overrideSlabNz = true;
    refOv.slabNz = 2;
    const ReconBatchResult refRes = reconstructNonV1VolumeWithIdentityGuard(
        *backend, scanDir.path(), info, geom, roi, darkField, airField, baseOpts,
        HardwareProfile::CpuOnly, refOv, nonV1Id, nullptr, nullptr);
    ASSERT_TRUE(refRes.ok) << refRes.errorText.toStdString();
    std::vector<QByteArray> ref6(6);
    for (int k = 0; k < 6; ++k) {
        ref6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
            QDir(refDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        ASSERT_FALSE(ref6[static_cast<std::size_t>(k)].isEmpty());
    }

    struct E2eCase {
        int readers;
        std::size_t targetSeq;
    };
    const std::vector<E2eCase> e2eCases = {
        {1, 0}, // 1 reader, parked on slab 2 next(0)
        {2, 0}, // 2 readers, parked on slab 2 next(0)
        {1, 1}, // 1 reader, consumed slab 2 frame 0, parked on slab 2 next(1)
    };
    for (const auto &ec : e2eCases) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        ReconExportOptions opts = baseOpts;
        opts.outputDir = outDir.path();
        HardwareOverrides ov;
        ov.overrideSlabNz = true;
        ov.slabNz = 2;
        ov.overrideReaderThreads = true;
        ov.readerThreads = ec.readers;

        std::atomic<bool> cancelFlag{false};
        std::mutex syncMu;
        std::condition_variable syncCv;
        bool consumerWaiting = false;
        bool workerCanceled = false;
        bool abortedWait = false;

        helical::setHelicalSlabStreamHookForTest([&](int s, int seq) {
            if (s == 1 && seq == -1) {
                helical::ParallelProjectionStreamTestHooks sh;
                sh.onConsumerWaiting = [&](std::size_t seqIdx) {
                    if (seqIdx != ec.targetSeq) return;
                    {
                        std::lock_guard<std::mutex> lk(syncMu);
                        consumerWaiting = true;
                    }
                    syncCv.notify_all();
                };
                sh.onWorkerBeforeDispatchCheck = [&](std::size_t pendingNext) {
                    if (pendingNext < ec.targetSeq) return;
                    std::unique_lock<std::mutex> lk(syncMu);
                    syncCv.wait_for(lk, std::chrono::seconds(5), [&]() { return consumerWaiting || abortedWait; });
                    if (consumerWaiting) {
                        cancelFlag.store(true);
                        workerCanceled = true;
                    }
                };
                helical::setParallelProjectionStreamTestHooksForTest(sh);
            }
        });

        auto fut = std::async(std::launch::async, [&]() -> ReconBatchResult {
            return reconstructNonV1VolumeWithIdentityGuard(
                *backend, scanDir.path(), info, geom, roi, darkField, airField, opts,
                HardwareProfile::CpuOnly, ov, nonV1Id, &cancelFlag, nullptr);
        });
        const auto status = fut.wait_for(std::chrono::seconds(10));
        if (status != std::future_status::ready) {
            {
                std::lock_guard<std::mutex> lk(syncMu);
                abortedWait = true;
            }
            cancelFlag.store(true);
            syncCv.notify_all();
        }
        helical::setHelicalSlabStreamHookForTest({});
        helical::setParallelProjectionStreamTestHooksForTest({});

        ASSERT_EQ(status, std::future_status::ready)
            << "Helical slab 2 cancel deadlocked for readers=" << ec.readers << " targetSeq=" << ec.targetSeq;
        const ReconBatchResult cRes = fut.get();
        EXPECT_TRUE(consumerWaiting) << "readers=" << ec.readers << " targetSeq=" << ec.targetSeq;
        EXPECT_TRUE(workerCanceled) << "readers=" << ec.readers << " targetSeq=" << ec.targetSeq;
        EXPECT_FALSE(cRes.ok);
        EXPECT_TRUE(cRes.canceled) << "err=" << cRes.errorText.toStdString();
        EXPECT_TRUE(cRes.executionProof.valid);
        EXPECT_TRUE(QDir(outDir.path()).entryList({QStringLiteral(".ctstudio_stage_*"), QStringLiteral("_prev_backup*")},
                                                  QDir::Dirs | QDir::Hidden).isEmpty());
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00000.tiff"))));
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("slice_00001.tiff"))));
        EXPECT_TRUE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"))));
        for (int k = 2; k < 6; ++k) {
            EXPECT_FALSE(QFileInfo::exists(
                QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))));
        }

        const ReconBatchResult rRes = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), info, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
        EXPECT_TRUE(rRes.ok) << rRes.errorText.toStdString();
        EXPECT_EQ(rRes.slicesWritten, 4);
        EXPECT_EQ(rRes.slicesSkipped, 2);
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      ref6[static_cast<std::size_t>(k)])
                << "readers=" << ec.readers << " targetSeq=" << ec.targetSeq << " k=" << k;
        }
    }
}

TEST(CtReconStreaming, NonV1HelicalVerifiedCacheIsolationPreventsPreviewPoisoningAndReusesAcrossSlabs) {
    // Review 6554106251 P1:
    //   1) Replacing proj_0028.raw (same byte size) at s=0, seq=-1 rejects with "Input projection changed"
    //      BOTH without preview AND when helical::reconstructSingleSlice() runs at z=-3mm in the hook.
    //      Restoring A and resuming writes 6/6 identical to A reference.
    //   2) Keeping A untouched on disk while previewing a different valid framePaths set B in the SAME
    //      directory at s=0, seq=-1 publishes 100% pure A (0 differing pixels), reuses verified frames
    //      across slabs (slabHitPct > 0), and resume writes 0 / skips 6 still byte-for-byte == A.
    //   3) Direct VerifiedProjectionCache checks verify isolation from global preview cache and exact
    //      key/precision enforcement (content digest, framePath, linear mapping, exactFloat32).
    QTemporaryDir scanDir;
    ASSERT_TRUE(scanDir.isValid());
    constexpr int detH = 24;
    constexpr int detW = 32;
    constexpr int nFrames = 64;
    constexpr float i0 = 20000.0f;

    auto writeRawFrames = [&](const QString &prefix, bool variantB) {
        std::vector<float> buf(static_cast<std::size_t>(detH) * detW, i0);
        for (int f = 0; f < nFrames; ++f) {
            if (!variantB) {
                const double ang = 2.0 * kPi * static_cast<double>(f) / 32.0;
                const int cx = detW / 2 + static_cast<int>(std::lround(4.0 * std::cos(ang)));
                const int cy = detH / 2 + static_cast<int>(std::lround(2.0 * std::sin(ang)));
                std::fill(buf.begin(), buf.end(), i0);
                for (int r = std::max(0, cy - 3); r <= std::min(detH - 1, cy + 3); ++r) {
                    for (int c = std::max(0, cx - 3); c <= std::min(detW - 1, cx + 3); ++c) {
                        buf[static_cast<std::size_t>(r) * detW + static_cast<std::size_t>(c)] = 12000.0f;
                    }
                }
            } else {
                std::fill(buf.begin(), buf.end(), 12000.0f);
                for (int r = 2; r < 18; ++r) {
                    for (int c = 11; c < 16; ++c) {
                        buf[static_cast<std::size_t>(r) * detW + static_cast<std::size_t>(c)] = 8500.0f;
                    }
                }
            }
            QFile pf(QDir(scanDir.path()).filePath(QStringLiteral("%1_%2.raw").arg(prefix).arg(f, 4, 10, QLatin1Char('0'))));
            ASSERT_TRUE(pf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            ASSERT_EQ(pf.write(reinterpret_cast<const char *>(buf.data()),
                               static_cast<qint64>(buf.size() * sizeof(float))),
                      static_cast<qint64>(buf.size() * sizeof(float)));
        }
    };
    writeRawFrames(QStringLiteral("proj"), /*variantB=*/false);
    writeRawFrames(QStringLiteral("altb"), /*variantB=*/true);

    const QString frame28Path = QDir(scanDir.path()).filePath(QStringLiteral("proj_0028.raw"));
    const QString altB28Path = QDir(scanDir.path()).filePath(QStringLiteral("altb_0028.raw"));
    const QByteArray origFrame28 = PlainPublishTestFixture::readFileBytes(frame28Path);
    const QByteArray altBFrame28 = PlainPublishTestFixture::readFileBytes(altB28Path);
    ASSERT_EQ(origFrame28.size(), 3072);
    ASSERT_EQ(altBFrame28.size(), 3072);
    ASSERT_NE(origFrame28, altBFrame28);

    ReconGeometry geom;
    geom.modality = ReconModality::Helical;
    geom.rawHeaderBytes = 0;
    geom.rawPixelType = RawProjectionPixelType::Float32;
    geom.rawBigEndian = false;
    geom.sodMm = 100.0; geom.sddMm = 200.0;
    geom.pixelWidthMm = 1.0; geom.pixelHeightMm = 1.0;
    geom.voxelWidthMm = 2.0; geom.voxelHeightMm = 2.0;
    geom.detCols = detW; geom.detRows = detH;
    geom.totalFrames = nFrames;
    geom.projsPerTurn = 32; geom.turns = 2.0;
    geom.pitchMmPerTurn = 8.0;
    geom.uCorPx = 15.5; geom.vCenterPx = 11.5;
    geom.rotationDir = RotationDirection::Clockwise;
    geom.helicalDir = HelicalDirection::Upward;
    geom.verticalFlip = false;
    geom.rebinRows = 32; geom.tdSmooth = 1;

    auto makeDatasetInfo = [&](const QString &prefix) {
        ReconDatasetInfo di;
        di.valid = true;
        di.directory = scanDir.path();
        di.format = ProjectionFormat::RawBinary;
        di.inferredModality = ReconModality::Helical;
        di.detectedGeometry = geom;
        for (int f = 0; f < nFrames; ++f) {
            di.framePaths.push_back(
                QDir(scanDir.path()).filePath(QStringLiteral("%1_%2.raw").arg(prefix).arg(f, 4, 10, QLatin1Char('0'))));
        }
        return di;
    };
    const ReconDatasetInfo infoA = makeDatasetInfo(QStringLiteral("proj"));
    const ReconDatasetInfo infoB = makeDatasetInfo(QStringLiteral("altb"));
    const ReconRoiBox roi{-8.0, 8.0, -8.0, 8.0, -6.0, 6.0}; // 8x8x6 at 2.0 mm
    const std::vector<float> airField(static_cast<std::size_t>(detW) * detH, i0);
    const std::vector<float> darkField;
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    auto backend = createReconBackend(ReconModality::Helical, ReconBackendKind::NativeKatsevichCpu);
    ASSERT_NE(backend, nullptr);
    const SessionV1ExpectedIdentity nonV1Id{QString(), QString(), ExpectedDatasetKind::ConfirmedNonV1};

    QTemporaryDir refDir;
    ASSERT_TRUE(refDir.isValid());
    ReconExportOptions baseOpts;
    baseOpts.outputDir = refDir.path();
    baseOpts.bitDepth = OutputBitDepth::UInt16;
    baseOpts.autoEstimateWindow = false;
    baseOpts.floatMin = -0.25f;
    baseOpts.floatMax = 0.25f;
    baseOpts.skipExistingSlabs = true;
    baseOpts.writeMetadataJson = true;
    baseOpts.backend = ReconBackendKind::NativeKatsevichCpu;

    const ReconBatchResult refRes = reconstructNonV1VolumeWithIdentityGuard(
        *backend, scanDir.path(), infoA, geom, roi, darkField, airField, baseOpts,
        HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
    ASSERT_TRUE(refRes.ok) << refRes.errorText.toStdString();
    ASSERT_EQ(refRes.slicesWritten, 6);
    std::vector<QByteArray> ref6(6);
    for (int k = 0; k < 6; ++k) {
        ref6[static_cast<std::size_t>(k)] = PlainPublishTestFixture::readFileBytes(
            QDir(refDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0'))));
        ASSERT_FALSE(ref6[static_cast<std::size_t>(k)].isEmpty());
    }

    auto writeBytesExact = [](const QString &path, const QByteArray &bytes) -> bool {
        QFile f(path);
        return f.open(QIODevice::WriteOnly | QIODevice::Truncate) && f.write(bytes) == bytes.size();
    };

    // Part 1 & 2: Replace proj_0028.raw at s=0, seq=-1 (without preview AND with interleaved single-slice preview)
    for (const bool runInterleavedPreview : {false, true}) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        ReconExportOptions opts = baseOpts;
        opts.outputDir = outDir.path();
        bool previewOk = false;
        std::atomic<bool> injected{false};
        helical::setHelicalSlabStreamHookForTest([&](int s, int seq) {
            if (s == 0 && seq == -1 && !injected.exchange(true)) {
                ASSERT_TRUE(writeBytesExact(frame28Path, altBFrame28));
                if (runInterleavedPreview) {
                    const auto prev = helical::reconstructSingleSlice(
                        infoA.toHelicalScanInfo(), geom.toHelicalParams(), roi.toHelicalRoi(),
                        airField, -3.0, HardwareProfile::CpuOnly);
                    previewOk = prev.ok;
                }
            }
        });
        const ReconBatchResult res = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), infoA, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
        helical::setHelicalSlabStreamHookForTest({});
        ASSERT_TRUE(writeBytesExact(frame28Path, origFrame28));

        EXPECT_TRUE(injected.load()) << "preview=" << runInterleavedPreview;
        if (runInterleavedPreview) EXPECT_TRUE(previewOk);
        EXPECT_FALSE(res.ok) << "preview=" << runInterleavedPreview;
        EXPECT_TRUE(res.errorText.contains(QStringLiteral("Input projection changed")))
            << "preview=" << runInterleavedPreview << " err=" << res.errorText.toStdString();
        EXPECT_TRUE(QDir(outDir.path()).entryList({QStringLiteral("*.tif*")}, QDir::Files).isEmpty());
        EXPECT_FALSE(QFileInfo::exists(QDir(outDir.path()).filePath(QStringLiteral("recon_metadata.json"))));

        // Restoring original proj_0028.raw and resuming cleanly produces 6/6 == ref6
        const ReconBatchResult rec = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), infoA, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
        EXPECT_TRUE(rec.ok) << rec.errorText.toStdString();
        EXPECT_EQ(rec.slicesWritten, 6);
        EXPECT_EQ(rec.slicesSkipped, 0);
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      ref6[static_cast<std::size_t>(k)])
                << "preview=" << runInterleavedPreview << " k=" << k;
        }
    }

    // Part 3: Unchanged disk A + preview alien framePaths (infoB) or own infoA in the SAME directory at s=0, seq=-1
    for (const bool previewAlienB : {true, false}) {
        QTemporaryDir outDir;
        ASSERT_TRUE(outDir.isValid());
        ReconExportOptions opts = baseOpts;
        opts.outputDir = outDir.path();
        bool previewOk = false;
        bool observedCrossSlabCacheHit = false;
        std::atomic<bool> injected{false};
        helical::setHelicalSlabStreamHookForTest([&](int s, int seq) {
            if (s == 0 && seq == -1 && !injected.exchange(true)) {
                const auto &prevInfo = previewAlienB ? infoB : infoA;
                const auto prev = helical::reconstructSingleSlice(
                    prevInfo.toHelicalScanInfo(), geom.toHelicalParams(), roi.toHelicalRoi(),
                    airField, -3.0, HardwareProfile::CpuOnly);
                previewOk = prev.ok;
            }
        });
        const ReconBatchResult res = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), infoA, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr,
            [&](const ReconProgress &pr) {
                // Slab 2/3 stageText reports "F32 RAM <N>%" when overlapping projections hit VerifiedProjectionCache
                if (pr.completedSlabs >= 2 && pr.stageText.contains(QStringLiteral("F32 RAM ")) &&
                    !pr.stageText.contains(QStringLiteral("F32 RAM 0%"))) {
                    observedCrossSlabCacheHit = true;
                }
            });
        helical::setHelicalSlabStreamHookForTest({});

        EXPECT_TRUE(injected.load());
        EXPECT_TRUE(previewOk);
        ASSERT_TRUE(res.ok) << res.errorText.toStdString();
        EXPECT_EQ(res.slicesWritten, 6);
        EXPECT_TRUE(observedCrossSlabCacheHit) << "Same-job verified cache must reuse overlapping projections across slabs";
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      ref6[static_cast<std::size_t>(k)])
                << "alienB=" << previewAlienB << " k=" << k;
        }

        // Subsequent resume skips all 6 verified slices and preserves byte-for-byte parity
        const ReconBatchResult resumeRes = reconstructNonV1VolumeWithIdentityGuard(
            *backend, scanDir.path(), infoA, geom, roi, darkField, airField, opts,
            HardwareProfile::CpuOnly, ov, nonV1Id, nullptr, nullptr);
        ASSERT_TRUE(resumeRes.ok) << resumeRes.errorText.toStdString();
        EXPECT_EQ(resumeRes.slicesWritten, 0);
        EXPECT_EQ(resumeRes.slicesSkipped, 6);
        for (int k = 0; k < 6; ++k) {
            EXPECT_EQ(PlainPublishTestFixture::readFileBytes(
                          QDir(outDir.path()).filePath(QStringLiteral("slice_%1.tiff").arg(k, 5, 10, QLatin1Char('0')))),
                      ref6[static_cast<std::size_t>(k)]);
        }
    }

    // Part 4: Direct VerifiedProjectionCache key isolation (digest, path, mapping, precision, preview separation)
    {
        helical::clearProjectionMemoryCache();
        const auto hInfoA = infoA.toHelicalScanInfo();
        const auto hInfoB = infoB.toHelicalScanInfo();
        const auto hParams = geom.toHelicalParams();
        bool allReadable = false;
        std::vector<helical::CommittedSliceRecord> recA, recB;
        ASSERT_FALSE(helical::computeHelicalProjectionContentDigest(hInfoA, nFrames, &allReadable, &recA).isEmpty());
        ASSERT_TRUE(allReadable);
        ASSERT_FALSE(helical::computeHelicalProjectionContentDigest(hInfoB, nFrames, &allReadable, &recB).isEmpty());
        ASSERT_TRUE(allReadable);

        // Populate global preview cache with B frames
        {
            helical::ParallelProjectionStream prevStream(
                hInfoB, hParams, {0, 1}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(prevStream.next(0, &fp));
        }

        // Verified stream without verifiedCache MUST bypass global preview cache even if populateCache=true
        {
            helical::ParallelProjectionStream vStreamNoCache(
                hInfoA, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 0, 1, 1, &recA, nullptr);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(vStreamNoCache.next(0, &fp));
            EXPECT_EQ(vStreamNoCache.cacheHits(), 0U);
        }

        auto vCache = std::make_shared<helical::VerifiedProjectionCache>(64ULL * 1024 * 1024);
        // Populate verified cache with A frame 0 (exact float32)
        std::vector<float> expectedA0;
        {
            helical::ParallelProjectionStream s1(
                hInfoA, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &recA, vCache);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(s1.next(0, &fp));
            ASSERT_NE(fp, nullptr);
            expectedA0 = *fp;
            EXPECT_EQ(s1.cacheHits(), 0U);
        }
        EXPECT_EQ(vCache->entryCount(), 1U);

        // Exact same identity hits verified cache
        {
            helical::ParallelProjectionStream sHit(
                hInfoA, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &recA, vCache);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(sHit.next(0, &fp));
            EXPECT_EQ(sHit.cacheHits(), 1U);
            EXPECT_EQ(*fp, expectedA0);
        }
        // Different framePath / digest (infoB) misses verified cache
        {
            helical::ParallelProjectionStream sB(
                hInfoB, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &recB, vCache);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(sB.next(0, &fp));
            EXPECT_EQ(sB.cacheHits(), 0U);
            EXPECT_NE(*fp, expectedA0);
        }
        // Different FrameLinearMapping misses verified cache
        {
            auto hInfoMapped = hInfoA;
            hInfoMapped.frameMappings.resize(static_cast<std::size_t>(nFrames));
            hInfoMapped.frameMappings[0] = helical::FrameLinearMapping{true, 2.0, 5.0};
            helical::ParallelProjectionStream sMap(
                hInfoMapped, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &recA, vCache);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(sMap.next(0, &fp));
            EXPECT_EQ(sMap.cacheHits(), 0U);
        }
        // Mismatched expectedSha256 misses verified cache and rejects on disk verification
        {
            auto badRecA = recA;
            badRecA[0].sha256 = QString(64, QLatin1Char('0'));
            helical::ParallelProjectionStream sBadDigest(
                hInfoA, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &badRecA, vCache);
            std::shared_ptr<const std::vector<float>> fp;
            QString err;
            EXPECT_FALSE(sBadDigest.next(0, &fp, &err));
            EXPECT_EQ(sBadDigest.cacheHits(), 0U);
            EXPECT_TRUE(err.contains(QStringLiteral("Input projection changed"))) << err.toStdString();
        }
        // Compact q16 entry MUST NOT satisfy a requireExactFloat32=true request
        {
            auto qCache = std::make_shared<helical::VerifiedProjectionCache>(4096ULL);
            // 2 frames * 3072B = 6144B > 4096B budget => forceExactFloat32Cache=false stores compact q16 (1536B)
            helical::ParallelProjectionStream sCompact(
                hInfoA, hParams, {0, 1}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/false, 4096ULL, 1, 1, &recA, qCache);
            std::shared_ptr<const std::vector<float>> fp;
            ASSERT_TRUE(sCompact.next(0, &fp));
            ASSERT_TRUE(sCompact.next(1, &fp));
            ASSERT_GT(qCache->entryCount(), 0U);

            helical::ParallelProjectionStream sExact(
                hInfoA, hParams, {0}, 1, HardwareProfile::CpuOnly, /*populateCache=*/true,
                nullptr, /*forceExactFloat32Cache=*/true, 64ULL * 1024 * 1024, 1, 1, &recA, qCache);
            ASSERT_TRUE(sExact.next(0, &fp));
            EXPECT_EQ(sExact.cacheHits(), 0U);
        }
    }
}

TEST(CtReconStreaming, SessionV1HelicalPreviewParityAcrossZConventionsDirectionsAndArchiveSwap) {
    // Review 6554571668 P1:
    //   1) Session V1 HelicalCBCT LineIntegral single-slice preview must reuse official measured poses,
    //      Z convention (FirstFrame / Midpoint), direction (Upward / Downward), intensity domain
    //      (no double -log on LineIntegral), and direct mapping (u/v=25.25/12).
    //   2) Hot-switching archive A -> B at the SAME directory path with identical relative filenames
    //      must never serve stale A projections, must match fresh B pixel-for-pixel, and consecutive
    //      previews of the same B must still reuse the isolated V1 preview cache.
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());

    constexpr int rawW = 56, rawH = 48;
    constexpr int roiX = 4, roiY = 10, detCols = 48, detRows = 32;
    constexpr int totalFrames = 72, projsPerTurn = 36;
    constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 12.0;
    constexpr double dzStep = pitch / static_cast<double>(projsPerTurn);
    constexpr double szOrigin = 100.0, dzOrigin = 102.0;
    constexpr double ppRawX = 28.5, ppRawY = 22.0, corRes = 0.75; // direct u/v = 25.25 / 12.0
    constexpr double uDirect = (ppRawX - roiX) + corRes;
    constexpr double vDirect = (ppRawY - roiY);

    struct Sphere { double cx, cy, cz, r, mu; };
    auto raySphereChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
        const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
        const double b = ex * dx + ey * dy + ez * dz;
        const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
        const double disc = b * b - c;
        return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
    };

    auto makeV1HelicalArchive = [&](const QString &dirPath, const QString &runId,
                                    const QString &dirStr, const QString &refStr,
                                    const std::vector<Sphere> &spheres) {
        QDir(dirPath).removeRecursively();
        ASSERT_TRUE(QDir().mkpath(dirPath));

        const double dirSign = (dirStr == QStringLiteral("Upward")) ? 1.0 : -1.0;
        const double totalTravel = dzStep * static_cast<double>(totalFrames - 1);

        QJsonObject helObj;
        helObj.insert(QStringLiteral("enabled"), true);
        helObj.insert(QStringLiteral("plannedPitchMmPerTurn"), pitch);
        helObj.insert(QStringLiteral("plannedTurns"), 2.0);
        helObj.insert(QStringLiteral("helicalDir"), dirStr);
        helObj.insert(QStringLiteral("zReferenceConvention"), refStr);
        helObj.insert(QStringLiteral("szOriginMm"), szOrigin);
        helObj.insert(QStringLiteral("dzOriginMm"), dzOrigin);
        helObj.insert(QStringLiteral("szToObjectZSign"), 1);

        ReconGeometry g;
        g.modality = ReconModality::Helical;
        g.sodMm = sod; g.sddMm = sdd;
        g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize;
        g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = uDirect; g.vCenterPx = vDirect;
        g.rotationDir = RotationDirection::Clockwise;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject detObj = sessObj.value(QStringLiteral("detector")).toObject();
        detObj.insert(QStringLiteral("rawWidth"), rawW);
        detObj.insert(QStringLiteral("rawHeight"), rawH);
        detObj.insert(QStringLiteral("roiX"), roiX);
        detObj.insert(QStringLiteral("roiY"), roiY);
        detObj.insert(QStringLiteral("roiWidth"), detCols);
        detObj.insert(QStringLiteral("roiHeight"), detRows);
        detObj.insert(QStringLiteral("outputWidth"), detCols);
        detObj.insert(QStringLiteral("outputHeight"), detRows);
        detObj.insert(QStringLiteral("principalPointRawX"), ppRawX);
        detObj.insert(QStringLiteral("principalPointRawY"), ppRawY);
        detObj.insert(QStringLiteral("corResidualPx"), corRes);
        sessObj.insert(QStringLiteral("detector"), detObj);
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);

        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < totalFrames; ++k) {
            const double angDeg = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double angRad = angDeg * kPi / 180.0;
            const double sz = szOrigin + dirSign * dzStep * static_cast<double>(k);
            const double dz = dzOrigin + dirSign * dzStep * static_cast<double>(k);
            const double zSrc = (refStr == QStringLiteral("FirstFrame"))
                                    ? (sz - szOrigin)
                                    : ((sz - szOrigin) - 0.5 * dirSign * totalTravel);
            const double ca = std::cos(angRad), sa = std::sin(angRad);
            // Match HelicalKatsevichCpu ray geometry: source at (sod*cos(a), sod*sin(a), zSrc)
            const double sx = sod * ca, sy = sod * sa;
            std::fill(frame.begin(), frame.end(), 0.0f);
            for (int r = 0; r < detRows; ++r) {
                const double dv = (static_cast<double>(r) - vDirect) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double du = (static_cast<double>(c) - uDirect) * psize;
                    // Detector pixel position in world coords:
                    const double px = (sod - sdd) * ca - du * sa;
                    const double py = (sod - sdd) * sa + du * ca;
                    const double pz = zSrc + dv;
                    double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                    const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                    rx /= rn; ry /= rn; rz /= rn;
                    double lineInt = 0.0;
                    for (const auto &sp : spheres) {
                        lineInt += sp.mu * raySphereChord(sx, sy, zSrc, rx, ry, rz, sp);
                    }
                    frame[static_cast<std::size_t>(r) * detCols + static_cast<std::size_t>(c)] = static_cast<float>(lineInt);
                }
            }
            w.appendProjectionFloat32Raw(k + 1, frame, detCols, detRows, angDeg, sz, dz, 0.0);
        }
        w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
    };

    auto pearsonCorr = [](const std::vector<float> &a, const std::vector<float> &b) -> double {
        if (a.size() != b.size() || a.empty()) return 0.0;
        double ma = 0.0, mb = 0.0;
        for (std::size_t i = 0; i < a.size(); ++i) { ma += a[i]; mb += b[i]; }
        ma /= static_cast<double>(a.size()); mb /= static_cast<double>(b.size());
        double num = 0.0, da = 0.0, db = 0.0;
        for (std::size_t i = 0; i < a.size(); ++i) {
            const double xa = a[i] - ma, xb = b[i] - mb;
            num += xa * xb; da += xa * xa; db += xb * xb;
        }
        return (da > 1e-18 && db > 1e-18) ? (num / std::sqrt(da * db)) : 0.0;
    };

    auto loadSliceF32 = [](const QString &path, std::vector<float> *out) -> bool {
        io::LoadedCtImage img;
        QString err;
        if (!io::loadCtImageFile(path, &img, &err, -1, io::ImageDecodeOptions::forBatch()) ||
            !img.native || img.native->type != io::RawPixelType::Float32) {
            return false;
        }
        const int w = img.native->width, h = img.native->height;
        out->resize(static_cast<std::size_t>(w) * h);
        const auto *base = static_cast<const std::uint8_t *>(img.native->nativeDataPtr());
        const std::size_t stride = img.native->nativeRowStrideBytes();
        for (int r = 0; r < h; ++r) {
            std::memcpy(out->data() + static_cast<std::size_t>(r) * w, base + static_cast<std::size_t>(r) * stride,
                        static_cast<std::size_t>(w) * sizeof(float));
        }
        return true;
    };

    // Part 1: Verify ALL 4 combinations (FirstFrame/Midpoint x Upward/Downward) vs official Float32 export
    struct Combo {
        QString dirStr;
        QString refStr;
        double zMin, zMax;
        double centerZ;
        int checkSliceA, checkSliceB;
    };
    const std::vector<Combo> combos = {
        {QStringLiteral("Upward"), QStringLiteral("FirstFrame"), 8.0, 14.0, 11.0, 5, 6},
        {QStringLiteral("Downward"), QStringLiteral("FirstFrame"), -14.0, -8.0, -11.0, 5, 6},
        {QStringLiteral("Upward"), QStringLiteral("Midpoint"), -3.0, 3.0, -1.0, 3, 4},
        {QStringLiteral("Downward"), QStringLiteral("Midpoint"), -3.0, 3.0, 1.0, 7, 8},
    };
    for (std::size_t ci = 0; ci < combos.size(); ++ci) {
        const auto &cb = combos[ci];
        const QString archDir = tmp.filePath(QStringLiteral("combo_%1").arg(ci));
        const QString outOff = tmp.filePath(QStringLiteral("combo_out_%1").arg(ci));
        ASSERT_TRUE(QDir().mkpath(outOff));
        // Asymmetric dual spheres: primary sphere at (-3.0, +1.5, centerZ), marker at (+3.5, -2.5, centerZ)
        const std::vector<Sphere> spheres = {
            {-3.0, 1.5, cb.centerZ, 2.8, 0.22},
            {3.5, -2.5, cb.centerZ, 1.5, 0.16},
        };
        makeV1HelicalArchive(archDir, QStringLiteral("combo-run-%1").arg(ci), cb.dirStr, cb.refStr, spheres);

        const ReconDatasetInfo scanned = scanReconDataset(archDir);
        ASSERT_TRUE(scanned.valid && scanned.isSessionV1Archive);
        ReconGeometry reqG = scanned.detectedGeometry;
        reqG.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
        reqG.voxelWidthMm = vox;
        reqG.voxelHeightMm = vox;
        const ReconRoiBox roi{-8.0, 8.0, -8.0, 8.0, cb.zMin, cb.zMax};

        ReconExportOptions expF32;
        expF32.outputDir = outOff;
        expF32.bitDepth = OutputBitDepth::Float32;
        expF32.autoEstimateWindow = false;
        expF32.skipExistingSlabs = false;
        expF32.writeMetadataJson = true;

        const SessionV1ExpectedIdentity id{scanned.sessionV1RunId, scanned.sessionV1Sha256,
                                           ExpectedDatasetKind::ConfirmedSessionV1};
        const auto offOut = exportSessionV1OfficialVolume(archDir, reqG, roi, expF32, HardwareProfile::CpuOnly, nullptr, nullptr, id);
        ASSERT_TRUE(offOut.batchResult.ok) << "ci=" << ci << " err=" << offOut.batchResult.errorText.toStdString();
        ASSERT_EQ(offOut.batchResult.slicesWritten, 12);

        clearSessionV1PreviewCache();
        for (const int sliceIdx : {cb.checkSliceA, cb.checkSliceB}) {
            const double zPhys = cb.zMin + (static_cast<double>(sliceIdx) + 0.5) * vox;
            const auto prev = reconstructSessionV1PreviewSlice(
                archDir, reqG, roi, zPhys, HardwareProfile::CpuOnly, id, scanned.cacheIdentityToken);
            ASSERT_TRUE(prev.slice.ok) << "ci=" << ci << " slice=" << sliceIdx << " err=" << prev.slice.errorText.toStdString();
            EXPECT_EQ(prev.slice.width, 32);
            EXPECT_EQ(prev.slice.height, 32);
            EXPECT_GT(prev.slice.maxVal, 0.05f) << "Preview must NOT be all-zero for ci=" << ci << " slice=" << sliceIdx;

            std::vector<float> offPix;
            const QString sliceFile = sessionSliceTiffPath(outOff, expF32.filePrefix, sliceIdx);
            ASSERT_TRUE(loadSliceF32(sliceFile, &offPix));
            ASSERT_EQ(prev.slice.pixels.size(), offPix.size());
            float maxDiff = 0.0f;
            for (std::size_t p = 0; p < offPix.size(); ++p) {
                maxDiff = std::max(maxDiff, std::abs(prev.slice.pixels[p] - offPix[p]));
            }
            EXPECT_LT(maxDiff, 1e-4f) << "ci=" << ci << " slice=" << sliceIdx;
            EXPECT_GT(pearsonCorr(prev.slice.pixels, offPix), 0.99999) << "ci=" << ci << " slice=" << sliceIdx;
        }
    }

    // Part 2: Same-path hot-swap A -> B (Midpoint, identical relative filenames, different runId)
    //         + consecutive same-B cache reuse verification
    const QString hotDir = tmp.filePath(QStringLiteral("hot_swap_same_path"));
    const QString freshBDir = tmp.filePath(QStringLiteral("fresh_b_path"));
    const std::vector<Sphere> spheresA = {{-3.5, 1.0, -1.0, 2.8, 0.25}, {2.5, -2.5, -1.0, 1.4, 0.14}};
    const std::vector<Sphere> spheresB = {{+3.5, 1.0, -1.0, 2.8, 0.25}, {-2.5, -2.5, -1.0, 1.4, 0.14}};
    makeV1HelicalArchive(hotDir, QStringLiteral("run-swap-A"), QStringLiteral("Upward"), QStringLiteral("Midpoint"), spheresA);
    makeV1HelicalArchive(freshBDir, QStringLiteral("run-swap-B"), QStringLiteral("Upward"), QStringLiteral("Midpoint"), spheresB);

    const ReconRoiBox midRoi{-8.0, 8.0, -8.0, 8.0, -3.0, 3.0};
    clearSessionV1PreviewCache();
    const auto scanA = scanReconDataset(hotDir);
    ASSERT_TRUE(scanA.valid && scanA.isSessionV1Archive);
    ReconGeometry reqA = scanA.detectedGeometry;
    reqA.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
    reqA.voxelWidthMm = vox; reqA.voxelHeightMm = vox;
    const SessionV1ExpectedIdentity idA{scanA.sessionV1RunId, scanA.sessionV1Sha256, ExpectedDatasetKind::ConfirmedSessionV1};
    const auto prevA = reconstructSessionV1PreviewSlice(hotDir, reqA, midRoi, -1.25, HardwareProfile::CpuOnly, idA, scanA.cacheIdentityToken);
    ASSERT_TRUE(prevA.slice.ok);

    // Replace hotDir in-place with B (same relative filenames, different runId) WITHOUT manually clearing cache
    makeV1HelicalArchive(hotDir, QStringLiteral("run-swap-B"), QStringLiteral("Upward"), QStringLiteral("Midpoint"), spheresB);
    const auto scanB = scanReconDataset(hotDir);
    ASSERT_TRUE(scanB.valid && scanB.isSessionV1Archive);
    ASSERT_EQ(scanB.sessionV1RunId, QStringLiteral("run-swap-B"));
    ReconGeometry reqB = scanB.detectedGeometry;
    reqB.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
    reqB.voxelWidthMm = vox; reqB.voxelHeightMm = vox;
    const SessionV1ExpectedIdentity idB{scanB.sessionV1RunId, scanB.sessionV1Sha256, ExpectedDatasetKind::ConfirmedSessionV1};

    const auto hotB1 = reconstructSessionV1PreviewSlice(hotDir, reqB, midRoi, -1.25, HardwareProfile::CpuOnly, idB, scanB.cacheIdentityToken);
    ASSERT_TRUE(hotB1.slice.ok);
    EXPECT_EQ(hotB1.previewCacheHits, 0U) << "First preview of reloaded B must NOT hit A's cached frames";
    // Consecutive preview of SAME B at Z=-0.75 MUST reuse B's cached projections
    const auto hotB2 = reconstructSessionV1PreviewSlice(hotDir, reqB, midRoi, -0.75, HardwareProfile::CpuOnly, idB, scanB.cacheIdentityToken);
    ASSERT_TRUE(hotB2.slice.ok);
    EXPECT_GT(hotB2.previewCacheHits, 0U) << "Consecutive preview of same B must reuse isolated V1 preview cache";

    // Compare against completely fresh B with cleared cache
    clearSessionV1PreviewCache();
    const auto scanFreshB = scanReconDataset(freshBDir);
    const SessionV1ExpectedIdentity idFreshB{scanFreshB.sessionV1RunId, scanFreshB.sessionV1Sha256, ExpectedDatasetKind::ConfirmedSessionV1};
    const auto freshB1 = reconstructSessionV1PreviewSlice(freshBDir, reqB, midRoi, -1.25, HardwareProfile::CpuOnly, idFreshB, scanFreshB.cacheIdentityToken);
    const auto freshB2 = reconstructSessionV1PreviewSlice(freshBDir, reqB, midRoi, -0.75, HardwareProfile::CpuOnly, idFreshB, scanFreshB.cacheIdentityToken);
    ASSERT_TRUE(freshB1.slice.ok && freshB2.slice.ok);
    EXPECT_EQ(hotB1.slice.pixels, freshB1.slice.pixels);
    EXPECT_EQ(hotB2.slice.pixels, freshB2.slice.pixels);

    // Verify B differs strongly from A and peak X shifted from left (<16) to right (>16)
    auto peakCol = [](const std::vector<float> &pix, int w, int h) -> int {
        float best = -1e30f; int bestC = -1;
        for (int r = 0; r < h; ++r) {
            for (int c = 0; c < w; ++c) {
                const float v = pix[static_cast<std::size_t>(r) * w + c];
                if (v > best) { best = v; bestC = c; }
            }
        }
        return bestC;
    };
    EXPECT_LT(peakCol(prevA.slice.pixels, 32, 32), 16);
    EXPECT_GT(peakCol(hotB1.slice.pixels, 32, 32), 16);
}

TEST(CtReconStreaming, SessionV1HelicalPreviewBhcZeroPercentCustomAndRarParityWithPartialScanNotice) {
    // Review 6555099279 P1 & P2:
    //   P1: Explicit 0% BHC strength (even with SteelCopper preset retained) must resolve to identity (1,0,0)
    //       across preview and official export (matching BHC Off), 80% SteelCopper must apply identically in both,
    //       and Custom polynomial coefficients must be preserved verbatim in both.
    //   P2: Full-archive (72/72) Session V1 Helical preview with Projection Stripe Median RAR must match
    //       official Stage-2 RAR slice bit-for-bit; partial-scan (52/72) preview must explicitly report
    //       Projection Stripe Median RAR in deferredArtifacts instead of silently omitting it.
    {
        BeamHardeningConfig cfg;
        cfg.enabled = true;
        applyBhcMaterialPreset(&cfg, BhcMaterialPreset::SteelCopper);
        EXPECT_DOUBLE_EQ(cfg.strengthPct, 80.0);
        double c80[3] = {};
        resolveEffectiveBhcPolyCoeffs(cfg, c80);
        EXPECT_NEAR(c80[0], 1.0, 1e-9);
        EXPECT_GT(c80[1], 0.15);

        // User retains SteelCopper preset but explicitly sets strength to 0% -> MUST NOT fall back to 80%!
        cfg.strengthPct = 0.0;
        bhcStrengthToPolyCoeffs(0.0, cfg.polyCoeffs);
        double c0[3] = {};
        resolveEffectiveBhcPolyCoeffs(cfg, c0);
        EXPECT_DOUBLE_EQ(c0[0], 1.0);
        EXPECT_DOUBLE_EQ(c0[1], 0.0);
        EXPECT_DOUBLE_EQ(c0[2], 0.0);

        // Custom preset preserves explicit coefficients verbatim
        cfg.preset = BhcMaterialPreset::Custom;
        cfg.polyCoeffs[0] = 1.0; cfg.polyCoeffs[1] = 0.14; cfg.polyCoeffs[2] = 0.015;
        double cCustom[3] = {};
        resolveEffectiveBhcPolyCoeffs(cfg, cCustom);
        EXPECT_DOUBLE_EQ(cCustom[0], 1.0);
        EXPECT_DOUBLE_EQ(cCustom[1], 0.14);
        EXPECT_DOUBLE_EQ(cCustom[2], 0.015);
    }

    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    constexpr int rawW = 56, rawH = 48, roiX = 4, roiY = 10, detCols = 48, detRows = 32;
    constexpr int totalFrames = 72, projsPerTurn = 36;
    constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 12.0;
    constexpr double dzStep = pitch / static_cast<double>(projsPerTurn);
    constexpr double szOrigin = 100.0, dzOrigin = 102.0;
    constexpr double ppRawX = 28.5, ppRawY = 22.0, corRes = 0.75;
    constexpr double uDirect = (ppRawX - roiX) + corRes, vDirect = (ppRawY - roiY);

    struct Sphere { double cx, cy, cz, r, mu; };
    const std::vector<Sphere> spheres = {{-3.0, 1.5, 11.0, 2.8, 0.24}, {3.2, -2.0, 11.0, 1.5, 0.16}};
    auto raySphereChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
        const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
        const double b = ex * dx + ey * dy + ez * dz;
        const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
        const double disc = b * b - c;
        return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
    };

    auto buildArchive = [&](const QString &dirPath, const QString &runId, int committedCount) {
        QDir(dirPath).removeRecursively();
        ASSERT_TRUE(QDir().mkpath(dirPath));
        QJsonObject helObj{
            {QStringLiteral("enabled"), true}, {QStringLiteral("plannedPitchMmPerTurn"), pitch},
            {QStringLiteral("plannedTurns"), 2.0}, {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
            {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
            {QStringLiteral("szOriginMm"), szOrigin}, {QStringLiteral("dzOriginMm"), dzOrigin},
            {QStringLiteral("szToObjectZSign"), 1}};
        ReconGeometry g;
        g.modality = ReconModality::Helical; g.sodMm = sod; g.sddMm = sdd;
        g.detCols = detCols; g.detRows = detRows;
        g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
        g.uCorPx = uDirect; g.vCenterPx = vDirect; g.rotationDir = RotationDirection::Clockwise;

        QJsonObject sessObj = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
        sessObj.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
        QJsonObject detObj = sessObj.value(QStringLiteral("detector")).toObject();
        detObj.insert(QStringLiteral("rawWidth"), rawW); detObj.insert(QStringLiteral("rawHeight"), rawH);
        detObj.insert(QStringLiteral("roiX"), roiX); detObj.insert(QStringLiteral("roiY"), roiY);
        detObj.insert(QStringLiteral("roiWidth"), detCols); detObj.insert(QStringLiteral("roiHeight"), detRows);
        detObj.insert(QStringLiteral("outputWidth"), detCols); detObj.insert(QStringLiteral("outputHeight"), detRows);
        detObj.insert(QStringLiteral("principalPointRawX"), ppRawX); detObj.insert(QStringLiteral("principalPointRawY"), ppRawY);
        detObj.insert(QStringLiteral("corResidualPx"), corRes);
        sessObj.insert(QStringLiteral("detector"), detObj);
        QJsonObject traj = sessObj.value(QStringLiteral("plannedTrajectory")).toObject();
        traj.insert(QStringLiteral("helical"), helObj);
        sessObj.insert(QStringLiteral("plannedTrajectory"), traj);
        QJsonObject vp = sessObj.value(QStringLiteral("validationPolicy")).toObject();
        vp.insert(QStringLiteral("szDzSyncToleranceMm"), 0.05);
        sessObj.insert(QStringLiteral("validationPolicy"), vp);

        SessionWriterHelper w;
        w.runDir = dirPath;
        w.writeSessionJson(sessObj);
        std::vector<float> frame(static_cast<std::size_t>(detRows) * detCols, 0.0f);
        for (int k = 0; k < committedCount; ++k) {
            const double angDeg = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
            const double angRad = angDeg * kPi / 180.0;
            const double sz = szOrigin + dzStep * static_cast<double>(k);
            const double dz = dzOrigin + dzStep * static_cast<double>(k);
            const double zSrc = sz - szOrigin;
            const double ca = std::cos(angRad), sa = std::sin(angRad);
            const double sx = sod * ca, sy = sod * sa;
            for (int r = 0; r < detRows; ++r) {
                const double dv = (static_cast<double>(r) - vDirect) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double du = (static_cast<double>(c) - uDirect) * psize;
                    const double px = (sod - sdd) * ca - du * sa, py = (sod - sdd) * sa + du * ca, pz = zSrc + dv;
                    double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                    const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                    rx /= rn; ry /= rn; rz /= rn;
                    double li = 0.0;
                    for (const auto &sp : spheres) li += sp.mu * raySphereChord(sx, sy, zSrc, rx, ry, rz, sp);
                    // Inject deterministic detector column stripe bias so RAR produces clear measurable effect
                    if (c == 22) li += 0.08;
                    if (c == 29) li -= 0.06;
                    frame[static_cast<std::size_t>(r) * detCols + static_cast<std::size_t>(c)] = static_cast<float>(li);
                }
            }
            w.appendProjectionFloat32Raw(k + 1, frame, detCols, detRows, angDeg, sz, dz, 0.0);
        }
        if (committedCount >= totalFrames) {
            w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
        }
    };

    const QString fullDir = tmp.filePath(QStringLiteral("hel_art_full"));
    const QString partialDir = tmp.filePath(QStringLiteral("hel_art_partial"));
    buildArchive(fullDir, QStringLiteral("art-full-72"), totalFrames);
    buildArchive(partialDir, QStringLiteral("art-partial-52"), 52);

    const auto scanFull = scanReconDataset(fullDir);
    ASSERT_TRUE(scanFull.valid && scanFull.isSessionV1Archive);
    const ReconRoiBox roi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0};
    constexpr double zCheck = 10.75; // slice 5
    const SessionV1ExpectedIdentity idFull{scanFull.sessionV1RunId, scanFull.sessionV1Sha256,
                                           ExpectedDatasetKind::ConfirmedSessionV1};

    auto loadSliceF32 = [](const QString &path, std::vector<float> *out) -> bool {
        io::LoadedCtImage img; QString err;
        if (!io::loadCtImageFile(path, &img, &err, -1, io::ImageDecodeOptions::forBatch()) ||
            !img.native || img.native->type != io::RawPixelType::Float32) return false;
        const int w = img.native->width, h = img.native->height;
        out->resize(static_cast<std::size_t>(w) * h);
        const auto *base = static_cast<const std::uint8_t *>(img.native->nativeDataPtr());
        const std::size_t stride = img.native->nativeRowStrideBytes();
        for (int r = 0; r < h; ++r) {
            std::memcpy(out->data() + static_cast<std::size_t>(r) * w, base + static_cast<std::size_t>(r) * stride,
                        static_cast<std::size_t>(w) * sizeof(float));
        }
        return true;
    };
    auto maxAbsDiffVec = [](const std::vector<float> &a, const std::vector<float> &b) -> float {
        float m = 0.0f;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) m = std::max(m, std::abs(a[i] - b[i]));
        return m;
    };

    auto runPair = [&](const ReconGeometry &g, const QString &tag,
                       std::vector<float> *outPrev, std::vector<float> *outOff, QStringList *outDef = nullptr) {
        const QString outDir = tmp.filePath(QStringLiteral("off_%1").arg(tag));
        ASSERT_TRUE(QDir().mkpath(outDir));
        ReconExportOptions exp;
        exp.outputDir = outDir; exp.bitDepth = OutputBitDepth::Float32;
        exp.autoEstimateWindow = false; exp.skipExistingSlabs = false;
        const auto offRes = exportSessionV1OfficialVolume(fullDir, g, roi, exp, HardwareProfile::CpuOnly, nullptr, nullptr, idFull);
        ASSERT_TRUE(offRes.batchResult.ok) << tag.toStdString() << " err=" << offRes.batchResult.errorText.toStdString();
        ASSERT_TRUE(loadSliceF32(sessionSliceTiffPath(outDir, exp.filePrefix, 5), outOff));

        const auto prevRes = reconstructSessionV1PreviewSlice(
            fullDir, g, roi, zCheck, HardwareProfile::CpuOnly, idFull, scanFull.cacheIdentityToken);
        ASSERT_TRUE(prevRes.slice.ok) << tag.toStdString() << " prevErr=" << prevRes.slice.errorText.toStdString();
        *outPrev = prevRes.slice.pixels;
        if (outDef) *outDef = prevRes.deferredArtifacts;
        EXPECT_LT(maxAbsDiffVec(*outPrev, *outOff), 1e-4f) << "Preview vs Official mismatch for " << tag.toStdString();
    };

    ReconGeometry baseG = scanFull.detectedGeometry;
    baseG.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
    baseG.voxelWidthMm = vox; baseG.voxelHeightMm = vox;
    baseG.artifacts = {};

    std::vector<float> prevOff, offOff, prev80, off80, prev0, off0, prevCust, offCust, prevRar, offRar;
    QStringList defOff, defRar;
    runPair(baseG, QStringLiteral("bhc_off"), &prevOff, &offOff, &defOff);
    EXPECT_TRUE(defOff.isEmpty());

    // BHC 80% SteelCopper
    ReconGeometry g80 = baseG;
    g80.artifacts.bhc.enabled = true;
    g80.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
    applyBhcMaterialPreset(&g80.artifacts.bhc, BhcMaterialPreset::SteelCopper);
    runPair(g80, QStringLiteral("bhc_80"), &prev80, &off80);
    EXPECT_GT(maxAbsDiffVec(prev80, prevOff), 5e-4f) << "80% BHC must measurably change slice vs Off";

    // BHC 0% while retaining SteelCopper preset
    ReconGeometry g0 = g80;
    g0.artifacts.bhc.strengthPct = 0.0;
    bhcStrengthToPolyCoeffs(0.0, g0.artifacts.bhc.polyCoeffs);
    runPair(g0, QStringLiteral("bhc_0"), &prev0, &off0);
    EXPECT_EQ(prev0, prevOff) << "Explicit 0% BHC preview must match BHC Off identically";
    EXPECT_EQ(off0, offOff) << "Explicit 0% BHC official export must match BHC Off identically";

    // BHC Custom polynomial
    ReconGeometry gCust = baseG;
    gCust.artifacts.bhc.enabled = true;
    gCust.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
    gCust.artifacts.bhc.preset = BhcMaterialPreset::Custom;
    gCust.artifacts.bhc.polyCoeffs[0] = 1.0; gCust.artifacts.bhc.polyCoeffs[1] = 0.14; gCust.artifacts.bhc.polyCoeffs[2] = 0.015;
    runPair(gCust, QStringLiteral("bhc_custom"), &prevCust, &offCust);
    EXPECT_GT(maxAbsDiffVec(prevCust, prevOff), 5e-4f);
    EXPECT_GT(maxAbsDiffVec(prevCust, prev80), 5e-4f);

    // P2: Complete 72/72 archive with Projection Stripe Median RAR ON
    ReconGeometry gRar = baseG;
    gRar.artifacts.ring.enabled = true;
    gRar.artifacts.ring.method = RingRemovalMethod::ProjectionStripeMedian;
    gRar.artifacts.ring.strength = 0.8;
    gRar.artifacts.ring.radiusPx = 5;
    runPair(gRar, QStringLiteral("rar_on"), &prevRar, &offRar, &defRar);
    EXPECT_TRUE(defRar.isEmpty()) << "Complete 72/72 archive must apply Helical RAR directly, not defer";
    EXPECT_GT(maxAbsDiffVec(prevRar, prevOff), 5e-4f) << "RAR ON preview must measurably differ from RAR OFF";

    // P2: Partial 52/72 archive with Projection Stripe Median RAR ON -> MUST explicitly report deferred!
    const auto scanPart = scanReconDataset(partialDir);
    ASSERT_TRUE(scanPart.valid && scanPart.isSessionV1Archive);
    const SessionV1ExpectedIdentity idPart{scanPart.sessionV1RunId, scanPart.sessionV1Sha256,
                                           ExpectedDatasetKind::ConfirmedSessionV1};
    const auto partRes = reconstructSessionV1PreviewSlice(
        partialDir, gRar, roi, zCheck, HardwareProfile::CpuOnly, idPart, scanPart.cacheIdentityToken);
    ASSERT_TRUE(partRes.slice.ok) << partRes.slice.errorText.toStdString();
    ASSERT_FALSE(partRes.deferredArtifacts.isEmpty());
    EXPECT_TRUE(partRes.deferredArtifacts.join(QStringLiteral(", ")).contains(QStringLiteral("52/72")));
}

TEST(CtReconStreaming, LegacyBhcCheckpointFixturesRejectMixedResumeWhilePreservingOffBhcAndSameVersionParity) {
    // Reproduces legacy (bdda95ea) v8 checkpoints & V5 offline metadata where BHC effective-coefficient
    // resolution differed from current semantics (e.g. SingleMaterialPoly with preset=None, strengthPct=80,
    // polyCoeffs=(1,0,0) or Plastic/Composite 25% rounded c2=0.0019, or offline SteelCopper 0%).
    // Verifies:
    //  1) Legacy v8 Helical partial-slab (2/12) & TX (+10 mm) BHC-enabled checkpoints are rejected fail-closed
    //     (Conflict, publishable=false) instead of mixing 0% and 80% BHC slabs.
    //  2) Same-version pause/resume with BHC enabled recovers cleanly and matches fresh 80% BHC pixel-for-pixel.
    //  3) Legacy v8 BHC-OFF checkpoints keep exact digest compatibility and resume cleanly.
    //  4) Offline Unified LEAP resume rejects legacy V5 BHC-enabled metadata while keeping V5 BHC-OFF compatible.
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    QString err;

    auto hashStr = [](QCryptographicHash &h, const QString &s) {
        const QByteArray utf = s.toUtf8();
        const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
        if (!utf.isEmpty()) h.addData(utf);
    };
    auto hashI64 = [](QCryptographicHash &h, qint64 v) {
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
    };
    auto hashF64Bits = [](QCryptographicHash &h, double v) {
        if (v == 0.0) v = 0.0;
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&bits), sizeof(bits)));
    };
    // Exact pre-fix (bdda95ea) v8 digest byte stream (NO bhc-effective-poly/v2 suffix)
    auto computeLegacyV8Digest = [&](const ReconSessionHeader &header, const ReconRoiBox &roi,
                                     const IncrementalSessionOptions &opts) -> QString {
        ReconGeometry g = header.toBaseReconGeometry();
        if (std::isfinite(opts.voxelWidthOverrideMm) && opts.voxelWidthOverrideMm > 1e-6) {
            g.voxelWidthMm = opts.voxelWidthOverrideMm;
            g.voxelHeightMm = (std::isfinite(opts.voxelHeightOverrideMm) && opts.voxelHeightOverrideMm > 1e-6)
                                  ? opts.voxelHeightOverrideMm : opts.voxelWidthOverrideMm;
        } else if (std::isfinite(opts.voxelHeightOverrideMm) && opts.voxelHeightOverrideMm > 1e-6) {
            g.voxelHeightMm = opts.voxelHeightOverrideMm;
        }
        QCryptographicHash h(QCryptographicHash::Sha256);
        hashStr(h, QStringLiteral("ctstudio-incremental-options-digest/v8"));
        hashStr(h, QStringLiteral("recon-coord-mapping/v2-helical-ccw-grid-anchored"));
        hashStr(h, QStringLiteral("cbct-weighting/v3-view1-seam-provenance"));
        hashStr(h, QStringLiteral("helical-vcenter/v1-principal-point-y"));
        hashStr(h, QStringLiteral("center-policy/v1-acq-geometry-direct"));
        hashStr(h, header.runId);
        hashStr(h, header.rawSessionSha256.trimmed().toLower());
        hashStr(h, header.geomCalibVersion);
        hashI64(h, static_cast<int>(header.modality));
        hashI64(h, static_cast<int>(header.rotationDir));
        hashF64Bits(h, header.plannedAngularSpanDeg);
        hashI64(h, static_cast<int>(opts.centerPolicy));
        hashI64(h, opts.hasManualUCorOverride ? 1 : 0);
        if (opts.hasManualUCorOverride) hashF64Bits(h, opts.manualUCorOverridePx);
        hashI64(h, opts.hasManualVCenterOverride ? 1 : 0);
        if (opts.hasManualVCenterOverride) hashF64Bits(h, opts.manualVCenterOverridePx);
        hashI64(h, opts.allowZeroRayUncoveredSlices ? 1 : 0);
        hashF64Bits(h, header.detector.principalPointOutputX);
        hashF64Bits(h, header.detector.principalPointOutputY);
        hashF64Bits(h, header.detector.corResidualPx);
        hashI64(h, header.detector.principalPointDerivedFromRawSize ? 1 : 0);
        hashI64(h, header.helical.enabled ? 1 : 0);
        if (header.helical.enabled) {
            hashI64(h, static_cast<int>(header.helical.helicalDir));
            hashI64(h, static_cast<int>(header.helical.zReferenceConvention));
            hashI64(h, header.helical.szToObjectZSign);
        }
        hashStr(h, makeReconRoiSignature(roi, g));
        hashF64Bits(h, header.txOffset.effectiveTauMm());
        hashI64(h, static_cast<int>(opts.filterKernel));
        hashI64(h, static_cast<int>(opts.projectorModel));
        hashI64(h, static_cast<int>(opts.shortScanMode));
        hashI64(h, static_cast<int>(opts.exportOpts.bitDepth));
        hashStr(h, opts.exportOpts.filePrefix);
        hashI64(h, opts.exportOpts.autoEstimateWindow ? 1 : 0);
        if (!opts.exportOpts.autoEstimateWindow) {
            hashF64Bits(h, static_cast<double>(opts.exportOpts.floatMin));
            hashF64Bits(h, static_cast<double>(opts.exportOpts.floatMax));
        }
        hashI64(h, static_cast<int>(opts.exportOpts.backend));
        hashI64(h, opts.artifacts.ring.enabled ? 1 : 0);
        hashI64(h, static_cast<int>(opts.artifacts.ring.method));
        hashF64Bits(h, opts.artifacts.ring.strength);
        hashI64(h, opts.artifacts.ring.radiusPx);
        hashI64(h, opts.artifacts.ring.iterations);
        hashI64(h, opts.artifacts.bhc.enabled ? 1 : 0);
        hashI64(h, static_cast<int>(opts.artifacts.bhc.method));
        hashI64(h, static_cast<int>(opts.artifacts.bhc.preset));
        hashF64Bits(h, opts.artifacts.bhc.strengthPct);
        hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[0]);
        hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[1]);
        hashF64Bits(h, opts.artifacts.bhc.polyCoeffs[2]);
        hashI64(h, opts.artifacts.bhc.dualAutoThreshold ? 1 : 0);
        hashF64Bits(h, opts.artifacts.bhc.dualHighDensityThreshold);
        hashI64(h, opts.artifacts.bhc.dualIterations);
        hashI64(h, opts.artifacts.mar.enabled ? 1 : 0);
        hashI64(h, static_cast<int>(opts.artifacts.mar.method));
        hashI64(h, opts.artifacts.mar.autoThreshold ? 1 : 0);
        hashF64Bits(h, opts.artifacts.mar.metalThreshold);
        hashF64Bits(h, opts.artifacts.mar.strengthPct);
        hashI64(h, opts.artifacts.mar.dilationPx);
        hashI64(h, opts.enableProvisionalPreviewBeforeCor ? 1 : 0);
        hashI64(h, opts.executeDeferredStage2InFinalize ? 1 : 0);
        hashF64Bits(h, opts.autoCorSearchRangePx);
        hashF64Bits(h, opts.autoCorFineStepPx);
        hashF64Bits(h, opts.corReuseTolerancePx);
        hashI64(h, static_cast<qint64>(opts.historicalCorRecords.size()));
        for (const auto &hr : opts.historicalCorRecords) {
            hashI64(h, hr.valid ? 1 : 0);
            hashStr(h, hr.sourceRunId);
            hashStr(h, hr.geomCalibVersion);
            hashI64(h, static_cast<int>(hr.modality));
            hashStr(h, hr.detectorModel);
            hashStr(h, hr.detectorModeId);
            hashI64(h, hr.binX);
            hashI64(h, hr.binY);
            hashF64Bits(h, hr.verifiedCorResidualMm);
            hashF64Bits(h, hr.confidence);
        }
        return QString::fromLatin1(h.result().toHex());
    };

    auto rewriteCheckpointParamDigest = [](const QString &ckDir, const QString &newDigest) {
        const QString jsonPath = QDir(ckDir).filePath(QStringLiteral("checkpoint.json"));
        QFile f(jsonPath);
        ASSERT_TRUE(f.open(QIODevice::ReadOnly));
        QJsonObject obj = QJsonDocument::fromJson(f.readAll()).object();
        f.close();
        obj.insert(QStringLiteral("paramDigestSha256"), newDigest);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly | QIODevice::Truncate));
        f.write(QJsonDocument(obj).toJson(QJsonDocument::Compact));
        f.close();
    };
    auto maxAbsDiff = [](const std::vector<float> &a, const std::vector<float> &b) -> float {
        float m = 0.0f;
        for (std::size_t i = 0; i < std::min(a.size(), b.size()); ++i) m = std::max(m, std::abs(a[i] - b[i]));
        return m;
    };

    // ------------------------------------------------------------------------
    // Part 1: Helical partial-slab (2/12) fixtures (exact 72-frame 48x32 geometry)
    // ------------------------------------------------------------------------
    {
        constexpr int detCols = 48, detRows = 32, totalFrames = 72, projsPerTurn = 36;
        constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 12.0;
        constexpr double dzStep = pitch / static_cast<double>(projsPerTurn);
        constexpr double szOrigin = 100.0, dzOrigin = 102.0;
        const ReconRoiBox hRoi{-8.0, 8.0, -8.0, 8.0, 8.0, 14.0}; // 32x32x12
        const int hNz = hRoi.nz(vox);
        ASSERT_EQ(hNz, 12);

        struct Sphere { double cx, cy, cz, r, mu; };
        const std::vector<Sphere> spheres = {{-3.0, 1.5, 11.0, 2.8, 0.24}, {3.2, -2.0, 11.0, 1.5, 0.16}};
        auto raySphereChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
            const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
            const double b = ex * dx + ey * dy + ez * dz;
            const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
            const double disc = b * b - c;
            return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
        };

        std::vector<std::vector<float>> frames(static_cast<std::size_t>(totalFrames),
                                               std::vector<float>(static_cast<std::size_t>(detRows) * detCols, 0.0f));
        const double uMid = 0.5 * (detCols - 1), vMid = 0.5 * (detRows - 1);
        for (int k = 0; k < totalFrames; ++k) {
            const double angRad = (360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn)) * kPi / 180.0;
            const double zSrc = dzStep * static_cast<double>(k);
            const double ca = std::cos(angRad), sa = std::sin(angRad);
            const double sx = sod * ca, sy = sod * sa;
            for (int r = 0; r < detRows; ++r) {
                const double dv = (static_cast<double>(r) - vMid) * psize;
                for (int c = 0; c < detCols; ++c) {
                    const double du = (static_cast<double>(c) - uMid) * psize;
                    const double px = (sod - sdd) * ca - du * sa, py = (sod - sdd) * sa + du * ca, pz = zSrc + dv;
                    double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                    const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                    rx /= rn; ry /= rn; rz /= rn;
                    double li = 0.0;
                    for (const auto &sp : spheres) li += sp.mu * raySphereChord(sx, sy, zSrc, rx, ry, rz, sp);
                    frames[static_cast<std::size_t>(k)][static_cast<std::size_t>(r) * detCols + c] = static_cast<float>(li);
                }
            }
        }

        auto initHelicalArchive = [&](const QString &dirPath, const QString &runId, SessionWriterHelper *wOut) {
            ASSERT_TRUE(QDir().mkpath(dirPath));
            ReconGeometry g;
            g.modality = ReconModality::Helical; g.sodMm = sod; g.sddMm = sdd;
            g.detCols = detCols; g.detRows = detRows;
            g.pixelWidthMm = psize; g.pixelHeightMm = psize; g.voxelWidthMm = vox; g.voxelHeightMm = vox;
            g.uCorPx = uMid; g.vCenterPx = vMid; g.rotationDir = RotationDirection::Clockwise;
            QJsonObject sess = buildCbctSessionJson(runId, g, totalFrames, projsPerTurn, 720.0);
            sess.insert(QStringLiteral("scanKind"), QStringLiteral("HelicalCBCT"));
            QJsonObject traj = sess.value(QStringLiteral("plannedTrajectory")).toObject();
            traj.insert(QStringLiteral("helical"), QJsonObject{
                {QStringLiteral("enabled"), true}, {QStringLiteral("plannedPitchMmPerTurn"), pitch},
                {QStringLiteral("plannedTurns"), 2.0}, {QStringLiteral("helicalDir"), QStringLiteral("Upward")},
                {QStringLiteral("zReferenceConvention"), QStringLiteral("FirstFrame")},
                {QStringLiteral("szOriginMm"), szOrigin}, {QStringLiteral("dzOriginMm"), dzOrigin},
                {QStringLiteral("szToObjectZSign"), 1}});
            sess.insert(QStringLiteral("plannedTrajectory"), traj);
            wOut->runDir = dirPath;
            wOut->writeSessionJson(sess);
        };
        auto appendHelFrames = [&](SessionWriterHelper &w, int fromK, int toK, bool finalize) {
            for (int k = fromK; k < toK; ++k) {
                const double angDeg = 360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn);
                const double sz = szOrigin + dzStep * static_cast<double>(k);
                const double dz = dzOrigin + dzStep * static_cast<double>(k);
                w.appendProjectionFloat32Raw(k + 1, frames[static_cast<std::size_t>(k)], detCols, detRows, angDeg, sz, dz, 0.0);
            }
            if (finalize) w.writeFinalJson(QStringLiteral("Completed"), totalFrames, true);
        };

        auto makeHelOpts = [](const QString &outDir, const QString &tid, bool bhcOn,
                              BhcMaterialPreset preset, double strengthPct,
                              double c0 = 1.0, double c1 = 0.0, double c2 = 0.0) {
            IncrementalSessionOptions o;
            o.hardwareProfile = HardwareProfile::CpuOnly;
            o.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
            o.taskId = tid;
            o.voxelWidthOverrideMm = vox;
            o.voxelHeightOverrideMm = vox;
            o.maxResidentVolumeBytesOverride = 4096; // 1 slice per slab -> 12 slabs
            o.exportOpts.outputDir = outDir;
            o.exportOpts.bitDepth = OutputBitDepth::Float32;
            o.exportOpts.autoEstimateWindow = false;
            o.artifacts.ring.enabled = false;
            o.artifacts.bhc.enabled = bhcOn;
            o.artifacts.bhc.method = bhcOn ? BeamHardeningMethod::SingleMaterialPoly : BeamHardeningMethod::None;
            o.artifacts.bhc.preset = preset;
            o.artifacts.bhc.strengthPct = strengthPct;
            o.artifacts.bhc.polyCoeffs[0] = c0;
            o.artifacts.bhc.polyCoeffs[1] = c1;
            o.artifacts.bhc.polyCoeffs[2] = c2;
            return o;
        };

        // Build complete archive for fresh baselines
        const QString hFullDir = tmp.filePath(QStringLiteral("hel_bhc_full"));
        SessionWriterHelper wFull;
        initHelicalArchive(hFullDir, QStringLiteral("hel-bhc-legacy-fix"), &wFull);
        appendHelFrames(wFull, 0, totalFrames, true);

        auto runFreshHel = [&](const IncrementalSessionOptions &o, std::vector<std::vector<float>> *slicesOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(hFullDir, &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, o, &err)) << err.toStdString();
            ASSERT_EQ(s.progress().totalSlabs, 12);
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            slicesOut->resize(static_cast<std::size_t>(hNz));
            for (int z = 0; z < hNz; ++z) ASSERT_TRUE(s.copySliceFloat32(z, &(*slicesOut)[static_cast<std::size_t>(z)]));
        };

        const auto hOptsOff = makeHelOpts(tmp.filePath(QStringLiteral("h_fresh_off")), QStringLiteral("h_fresh_off"),
                                          false, BhcMaterialPreset::None, 0.0);
        const auto hOpts80Api = makeHelOpts(tmp.filePath(QStringLiteral("h_fresh_80")), QStringLiteral("h_fresh_80"),
                                            true, BhcMaterialPreset::None, 80.0, 1.0, 0.0, 0.0);
        const auto hOptsPlastic = makeHelOpts(tmp.filePath(QStringLiteral("h_fresh_pl")), QStringLiteral("h_fresh_pl"),
                                              true, BhcMaterialPreset::PlasticComposite, 25.0, 1.0, 0.0625, 0.0019);

        // Verify digest backward-compat (BHC OFF identical to legacy v8; BHC ON differs from legacy v8)
        {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(hFullDir, &err)) << err.toStdString();
            EXPECT_EQ(computeLegacyV8Digest(src->header(), hRoi, hOptsOff),
                      computeReconOptionsDigestSha256(src->header(), hRoi, hOptsOff))
                << "BHC-OFF digest must remain byte-for-byte compatible with legacy v8";
            EXPECT_NE(computeLegacyV8Digest(src->header(), hRoi, hOpts80Api),
                      computeReconOptionsDigestSha256(src->header(), hRoi, hOpts80Api))
                << "BHC-ON digest must diverge from legacy v8 to prevent mixed-BHC resume";
            EXPECT_NE(computeLegacyV8Digest(src->header(), hRoi, hOptsPlastic),
                      computeReconOptionsDigestSha256(src->header(), hRoi, hOptsPlastic));
        }

        std::vector<std::vector<float>> refHelOff, refHel80;
        runFreshHel(hOptsOff, &refHelOff);
        runFreshHel(hOpts80Api, &refHel80);
        EXPECT_GT(maxAbsDiff(refHel80[6], refHelOff[6]), 5e-4f)
            << "New 80% strengthPct with poly=(1,0,0) must apply 80% BHC vs 0% baseline";

        // Helper: create a real paused Helical checkpoint after >=2 and <12 completed slabs
        auto createPausedHelPartial = [&](const QString &archDir,
                                          const IncrementalSessionOptions &pauseOpts,
                                          int *completedOut, QString *ckDirOut) {
            SessionWriterHelper w;
            initHelicalArchive(archDir, QStringLiteral("hel-bhc-legacy-fix"), &w);
            int committed = 0;
            appendHelFrames(w, 0, 20, false);
            committed = 20;
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(archDir, &err)) << err.toStdString();
            HelicalIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, hRoi, pauseOpts, &err)) << err.toStdString();
            ASSERT_EQ(s.progress().totalSlabs, 12);
            while (committed < totalFrames && s.progress().completedSlabs < 2) {
                appendHelFrames(w, committed, committed + 1, false);
                ++committed;
                ASSERT_TRUE(s.stepIncremental().ok);
            }
            ASSERT_GE(s.progress().completedSlabs, 2);
            ASSERT_LT(s.progress().completedSlabs, 12);
            s.requestPause(QStringLiteral("Pause at partial slabs"));
            const auto stP = s.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            ASSERT_TRUE(s.pauseStatus().checkpointPersisted);
            *completedOut = s.progress().completedSlabs;
            *ckDirOut = s.pauseStatus().taskCheckpointDir;
            // Finish committing remaining frames so resume sees full archive
            appendHelFrames(w, committed, totalFrames, true);
        };

        // 1a) Legacy v8 Helical partial-slab fixture (0%-BHC slabs on disk + legacy v8 digest for 80% BHC) -> REJECTED!
        {
            const QString archDir = tmp.filePath(QStringLiteral("hel_leg_80_arch"));
            const QString outDir = tmp.filePath(QStringLiteral("hel_leg_80_out"));
            int doneSlabs = 0; QString ckDir;
            const auto legacyBuildOpts = makeHelOpts(outDir, QStringLiteral("leg_h80"), false, BhcMaterialPreset::None, 0.0);
            createPausedHelPartial(archDir, legacyBuildOpts, &doneSlabs, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(archDir, &err)) << err.toStdString();
            const auto resumeOpts = makeHelOpts(outDir, QStringLiteral("leg_h80"), true, BhcMaterialPreset::None, 80.0, 1.0, 0.0, 0.0);
            rewriteCheckpointParamDigest(ckDir, computeLegacyV8Digest(src->header(), hRoi, resumeOpts));

            HelicalIncrementalReconSession sNew;
            QString openErr;
            EXPECT_FALSE(sNew.open(src, hRoi, resumeOpts, &openErr))
                << "Legacy v8 Helical BHC checkpoint MUST be rejected to avoid mixing 0% and 80% slabs";
            EXPECT_EQ(sNew.state(), SessionRunState::Conflict);
            EXPECT_FALSE(openErr.isEmpty());
            const auto fin = sNew.finalizeAndVerify();
            EXPECT_FALSE(fin.ok);
            EXPECT_FALSE(fin.publishable);
        }

        // 1b) Legacy v8 Plastic/Composite 25% (c2=0.0019) Helical fixture -> REJECTED!
        {
            const QString archDir = tmp.filePath(QStringLiteral("hel_leg_pl_arch"));
            const QString outDir = tmp.filePath(QStringLiteral("hel_leg_pl_out"));
            int doneSlabs = 0; QString ckDir;
            const auto legacyBuildOpts = makeHelOpts(outDir, QStringLiteral("leg_hpl"), false, BhcMaterialPreset::None, 0.0);
            createPausedHelPartial(archDir, legacyBuildOpts, &doneSlabs, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(archDir, &err)) << err.toStdString();
            const auto resumeOpts = makeHelOpts(outDir, QStringLiteral("leg_hpl"), true,
                                                BhcMaterialPreset::PlasticComposite, 25.0, 1.0, 0.0625, 0.0019);
            rewriteCheckpointParamDigest(ckDir, computeLegacyV8Digest(src->header(), hRoi, resumeOpts));

            HelicalIncrementalReconSession sNew;
            QString openErr;
            EXPECT_FALSE(sNew.open(src, hRoi, resumeOpts, &openErr));
            EXPECT_EQ(sNew.state(), SessionRunState::Conflict);
            EXPECT_FALSE(sNew.finalizeAndVerify().publishable);
        }

        // 1c) Same-version Helical partial-slab pause/resume with BHC 80% -> SUCCEEDS & matches fresh 80% exactly!
        {
            const QString archDir = tmp.filePath(QStringLiteral("hel_same_80_arch"));
            const QString outDir = tmp.filePath(QStringLiteral("hel_same_80_out"));
            int doneSlabs = 0; QString ckDir;
            const auto opts80 = makeHelOpts(outDir, QStringLiteral("same_h80"), true, BhcMaterialPreset::None, 80.0, 1.0, 0.0, 0.0);
            createPausedHelPartial(archDir, opts80, &doneSlabs, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(archDir, &err)) << err.toStdString();
            HelicalIncrementalReconSession sRes;
            ASSERT_TRUE(sRes.open(src, hRoi, opts80, &err)) << err.toStdString();
            EXPECT_TRUE(sRes.pauseStatus().checkpointPersisted);
            EXPECT_EQ(sRes.progress().completedSlabs, doneSlabs);
            ASSERT_TRUE(sRes.stepIncremental().ok);
            const auto fin = sRes.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            for (int z = 0; z < hNz; ++z) {
                std::vector<float> sl;
                ASSERT_TRUE(sRes.copySliceFloat32(z, &sl));
                EXPECT_LE(maxAbsDiff(sl, refHel80[static_cast<std::size_t>(z)]), 1e-5f)
                    << "Same-version BHC-80% resumed Helical slice " << z << " drifted from fresh";
            }
        }

        // 1d) Legacy v8 BHC-OFF Helical partial-slab checkpoint -> COMPATIBLE & matches fresh BHC-OFF!
        {
            const QString archDir = tmp.filePath(QStringLiteral("hel_off_compat_arch"));
            const QString outDir = tmp.filePath(QStringLiteral("hel_off_compat_out"));
            int doneSlabs = 0; QString ckDir;
            const auto optsOff = makeHelOpts(outDir, QStringLiteral("compat_hoff"), false, BhcMaterialPreset::None, 0.0);
            createPausedHelPartial(archDir, optsOff, &doneSlabs, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(archDir, &err)) << err.toStdString();
            rewriteCheckpointParamDigest(ckDir, computeLegacyV8Digest(src->header(), hRoi, optsOff));

            HelicalIncrementalReconSession sRes;
            ASSERT_TRUE(sRes.open(src, hRoi, optsOff, &err)) << err.toStdString();
            EXPECT_TRUE(sRes.pauseStatus().checkpointPersisted);
            EXPECT_EQ(sRes.progress().completedSlabs, doneSlabs);
            ASSERT_TRUE(sRes.stepIncremental().ok);
            const auto fin = sRes.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            for (int z = 0; z < hNz; ++z) {
                std::vector<float> sl;
                ASSERT_TRUE(sRes.copySliceFloat32(z, &sl));
                EXPECT_LE(maxAbsDiff(sl, refHelOff[static_cast<std::size_t>(z)]), 1e-5f);
            }
        }
    }

    // ------------------------------------------------------------------------
    // Part 2: TX (+10 mm) legacy v8 BHC fixture rejection, same-version parity & BHC-OFF compat
    // ------------------------------------------------------------------------
    {
        ReconGeometry gTx;
        gTx.modality = ReconModality::ConeBeam;
        gTx.sodMm = 200.0; gTx.sddMm = 400.0;
        gTx.detRows = 48; gTx.detCols = 80;
        gTx.pixelWidthMm = 1.0; gTx.pixelHeightMm = 1.0;
        gTx.voxelWidthMm = 0.5; gTx.voxelHeightMm = 0.5;
        gTx.uCorPx = 39.5; gTx.vCenterPx = 23.5;
        gTx.startAngleDeg = 0.0; gTx.angularSpanDeg = 360.0;
        gTx.totalFrames = 48; gTx.projsPerTurn = 48;
        gTx.txOffset.enabled = true; gTx.txOffset.txCenterMm = 120.0; gTx.txOffset.txActualMm = 130.0;
        gTx.txOffset.txSignToDetectorU = 1; gTx.offsetScan = true;
        const ReconRoiBox txRoi{-20.0, 20.0, -20.0, 20.0, -3.0, 3.0}; // 80x80x12
        const int txNx = txRoi.nx(0.5), txNy = txRoi.ny(0.5), txNz = txRoi.nz(0.5);
        ASSERT_EQ(txNz, 12);

        const std::vector<float> txPh = makeCylinderPinPhantom(txNx, txNy, txNz, txRoi.xMinMm, txRoi.yMinMm, txRoi.zMinMm,
                                                               0.5, 0.5, 15.0, 5.0, -3.5);
        LeapReconBackend cpuLeap(/*forceCpu=*/true);
        const ForwardProjectResult txFp = cpuLeap.forwardProjectVolume(gTx, txRoi, txPh, HardwareProfile::CpuOnly);
        ASSERT_TRUE(txFp.ok) << txFp.errorText.toStdString();
        const std::size_t txFrameN = static_cast<std::size_t>(gTx.detRows) * gTx.detCols;
        const auto txAngles = gTx.effectiveAnglesDeg();

        const QString txDir = tmp.filePath(QStringLiteral("tx_bhc_arch"));
        ASSERT_TRUE(QDir().mkpath(txDir));
        SessionWriterHelper wTx{txDir};
        wTx.writeSessionJson(buildCbctSessionJson(QStringLiteral("tx-bhc-legacy-fix"), gTx, 48, 48, 360.0));
        for (int i = 0; i < 48; ++i) {
            std::vector<float> f(txFp.projections.begin() + static_cast<std::size_t>(i) * txFrameN,
                                 txFp.projections.begin() + static_cast<std::size_t>(i + 1) * txFrameN);
            wTx.appendProjectionFloat32Raw(i + 1, f, gTx.detCols, gTx.detRows, txAngles[static_cast<std::size_t>(i)], 0.0, 0.0, 130.0);
        }
        wTx.writeFinalJson(QStringLiteral("Completed"), 48, true);

        auto makeTxOpts = [](const QString &outDir, const QString &tid, bool bhcOn, double strengthPct) {
            IncrementalSessionOptions o;
            o.hardwareProfile = HardwareProfile::CpuOnly;
            o.centerPolicy = ReconCenterPolicy::AcquisitionGeometryDirect;
            o.taskId = tid;
            o.exportOpts.outputDir = outDir;
            o.exportOpts.bitDepth = OutputBitDepth::Float32;
            o.exportOpts.autoEstimateWindow = false;
            o.artifacts.ring.enabled = false;
            o.artifacts.bhc.enabled = bhcOn;
            o.artifacts.bhc.method = bhcOn ? BeamHardeningMethod::SingleMaterialPoly : BeamHardeningMethod::None;
            o.artifacts.bhc.preset = BhcMaterialPreset::None;
            o.artifacts.bhc.strengthPct = strengthPct;
            o.artifacts.bhc.polyCoeffs[0] = 1.0;
            o.artifacts.bhc.polyCoeffs[1] = 0.0;
            o.artifacts.bhc.polyCoeffs[2] = 0.0;
            return o;
        };

        auto runFreshTx = [&](const IncrementalSessionOptions &o, std::vector<std::vector<float>> *slicesOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(txDir, &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, o, &err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);
            const auto fin = s.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            slicesOut->resize(static_cast<std::size_t>(txNz));
            for (int z = 0; z < txNz; ++z) ASSERT_TRUE(s.copySliceFloat32(z, &(*slicesOut)[static_cast<std::size_t>(z)]));
        };

        std::vector<std::vector<float>> refTxOff, refTx80;
        runFreshTx(makeTxOpts(tmp.filePath(QStringLiteral("tx_ref_off")), QStringLiteral("tx_ref_off"), false, 0.0), &refTxOff);
        runFreshTx(makeTxOpts(tmp.filePath(QStringLiteral("tx_ref_80")), QStringLiteral("tx_ref_80"), true, 80.0), &refTx80);
        EXPECT_GT(maxAbsDiff(refTx80[6], refTxOff[6]), 1e-3f);

        auto pauseTx = [&](const IncrementalSessionOptions &o, QString *ckDirOut) {
            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(txDir, &err)) << err.toStdString();
            LeapIncrementalReconSession s;
            ASSERT_TRUE(s.open(src, txRoi, o, &err)) << err.toStdString();
            ASSERT_TRUE(s.stepIncremental().ok);
            s.requestPause(QStringLiteral("TX pause"));
            const auto stP = s.stepIncremental();
            ASSERT_TRUE(stP.ok && stP.state == SessionRunState::Paused);
            ASSERT_TRUE(s.pauseStatus().checkpointPersisted);
            *ckDirOut = s.pauseStatus().taskCheckpointDir;
        };

        // 2a) Legacy v8 TX +10 mm checkpoint (0%-BHC slab on disk + legacy v8 digest for 80% BHC) -> REJECTED!
        {
            const QString outDir = tmp.filePath(QStringLiteral("tx_leg_80"));
            QString ckDir;
            pauseTx(makeTxOpts(outDir, QStringLiteral("tx_leg_80"), false, 0.0), &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(txDir, &err)) << err.toStdString();
            const auto resumeOpts = makeTxOpts(outDir, QStringLiteral("tx_leg_80"), true, 80.0);
            rewriteCheckpointParamDigest(ckDir, computeLegacyV8Digest(src->header(), txRoi, resumeOpts));

            LeapIncrementalReconSession sNew;
            QString openErr;
            EXPECT_FALSE(sNew.open(src, txRoi, resumeOpts, &openErr))
                << "Legacy v8 TX BHC checkpoint MUST be rejected instead of publishing 0%-BHC volume as 80% BHC";
            EXPECT_EQ(sNew.state(), SessionRunState::Conflict);
            EXPECT_FALSE(sNew.finalizeAndVerify().publishable);
        }

        // 2b) Same-version TX +10 mm pause/resume with BHC 80% -> SUCCEEDS & matches fresh 80% exactly!
        {
            const QString outDir = tmp.filePath(QStringLiteral("tx_same_80"));
            const auto opts80 = makeTxOpts(outDir, QStringLiteral("tx_same_80"), true, 80.0);
            QString ckDir;
            pauseTx(opts80, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(txDir, &err)) << err.toStdString();
            LeapIncrementalReconSession sRes;
            ASSERT_TRUE(sRes.open(src, txRoi, opts80, &err)) << err.toStdString();
            EXPECT_TRUE(sRes.pauseStatus().checkpointPersisted);
            EXPECT_EQ(sRes.progress().processedUpToIndex, 48);
            const auto fin = sRes.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            for (int z = 0; z < txNz; ++z) {
                std::vector<float> sl;
                ASSERT_TRUE(sRes.copySliceFloat32(z, &sl));
                EXPECT_LE(maxAbsDiff(sl, refTx80[static_cast<std::size_t>(z)]), 1e-5f);
            }
        }

        // 2c) Legacy v8 TX +10 mm BHC-OFF checkpoint -> COMPATIBLE & matches fresh BHC-OFF!
        {
            const QString outDir = tmp.filePath(QStringLiteral("tx_off_compat"));
            const auto optsOff = makeTxOpts(outDir, QStringLiteral("tx_off_compat"), false, 0.0);
            QString ckDir;
            pauseTx(optsOff, &ckDir);

            auto src = std::make_shared<CommittedStreamProjectionSource>();
            ASSERT_TRUE(src->open(txDir, &err)) << err.toStdString();
            rewriteCheckpointParamDigest(ckDir, computeLegacyV8Digest(src->header(), txRoi, optsOff));

            LeapIncrementalReconSession sRes;
            ASSERT_TRUE(sRes.open(src, txRoi, optsOff, &err)) << err.toStdString();
            EXPECT_TRUE(sRes.pauseStatus().checkpointPersisted);
            const auto fin = sRes.finalizeAndVerify();
            ASSERT_TRUE(fin.ok && fin.publishable) << fin.errorText.toStdString();
            for (int z = 0; z < txNz; ++z) {
                std::vector<float> sl;
                ASSERT_TRUE(sRes.copySliceFloat32(z, &sl));
                EXPECT_LE(maxAbsDiff(sl, refTxOff[static_cast<std::size_t>(z)]), 1e-5f);
            }
        }

        // ------------------------------------------------------------------------
        // Part 3: Offline Unified LEAP resume signature guard (V5 legacy BHC-ON rejected, BHC-OFF compatible)
        // ------------------------------------------------------------------------
        {
            const QString offProjDir = tmp.filePath(QStringLiteral("off_cbct_proj"));
            ASSERT_TRUE(QDir().mkpath(offProjDir));
            ReconGeometry gOff = gTx;
            gOff.txOffset.enabled = false; gOff.txOffset.txActualMm = 120.0; gOff.offsetScan = false;
            gOff.detRows = 24; gOff.detCols = 32; gOff.uCorPx = 15.5; gOff.vCenterPx = 11.5;
            gOff.totalFrames = 12; gOff.projsPerTurn = 12; gOff.anglesDeg.clear();
            const ReconRoiBox offRoi{-6.0, 6.0, -6.0, 6.0, -2.0, 2.0};
            const int oNx = offRoi.nx(0.5), oNy = offRoi.ny(0.5), oNz = offRoi.nz(0.5);
            const std::vector<float> oPh = makeCylinderPinPhantom(oNx, oNy, oNz, offRoi.xMinMm, offRoi.yMinMm, offRoi.zMinMm,
                                                                  0.5, 0.5, 4.5, 1.8, -1.0);
            const auto oFp = cpuLeap.forwardProjectVolume(gOff, offRoi, oPh, HardwareProfile::CpuOnly);
            ASSERT_TRUE(oFp.ok) << oFp.errorText.toStdString();
            const std::size_t oFrameN = static_cast<std::size_t>(gOff.detRows) * gOff.detCols;
            ReconDatasetInfo oInfo;
            oInfo.valid = true; oInfo.directory = offProjDir; oInfo.format = helical::ProjectionFormat::RawBinary;
            gOff.forceRawBinary = true; gOff.rawHeaderBytes = 0; gOff.rawPixelType = helical::RawProjectionPixelType::Float32;
            gOff.darkFlat.airMode = helical::AirFieldMode::FixedScalar; gOff.darkFlat.airFixedValue = 1.0;
            for (int i = 0; i < 12; ++i) {
                const QString p = QDir(offProjDir).filePath(QStringLiteral("proj_%1.raw").arg(i, 4, 10, QLatin1Char('0')));
                QFile pf(p);
                ASSERT_TRUE(pf.open(QIODevice::WriteOnly));
                std::vector<float> raw(oFrameN);
                for (std::size_t j = 0; j < oFrameN; ++j) {
                    raw[j] = std::exp(-oFp.projections[static_cast<std::size_t>(i) * oFrameN + j]);
                }
                pf.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(oFrameN * sizeof(float)));
                pf.close();
                oInfo.framePaths.push_back(p);
            }
            const std::vector<float> air(oFrameN, 1.0f);

            ReconGeometry gOffBhc0 = gOff;
            gOffBhc0.artifacts.bhc.enabled = true;
            gOffBhc0.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
            gOffBhc0.artifacts.bhc.preset = BhcMaterialPreset::SteelCopper;
            gOffBhc0.artifacts.bhc.strengthPct = 0.0;
            gOffBhc0.artifacts.bhc.polyCoeffs[0] = 1.0; gOffBhc0.artifacts.bhc.polyCoeffs[1] = 0.0; gOffBhc0.artifacts.bhc.polyCoeffs[2] = 0.0;

            const QString offOut = tmp.filePath(QStringLiteral("off_cbct_out"));
            ReconExportOptions eo;
            eo.outputDir = offOut; eo.bitDepth = OutputBitDepth::Float32;
            eo.autoEstimateWindow = false; eo.skipExistingSlabs = true; eo.writeMetadataJson = true;
            const auto b1 = cpuLeap.reconstructVolumeBatch(oInfo, gOffBhc0, offRoi, {}, air, eo, HardwareProfile::CpuOnly, {}, nullptr, nullptr);
            ASSERT_TRUE(b1.ok) << b1.errorText.toStdString();

            // Same-version BHC-ON offline resume succeeds cleanly
            const auto bSame = cpuLeap.reconstructVolumeBatch(oInfo, gOffBhc0, offRoi, {}, air, eo, HardwareProfile::CpuOnly, {}, nullptr, nullptr);
            ASSERT_TRUE(bSame.ok) << bSame.errorText.toStdString();
            EXPECT_EQ(bSame.slicesSkipped, oNz);

            // Exact pre-fix (bdda95ea) CTStudioUnifiedReconJobV5 signature (NO bhc-effective-poly/v2)
            auto computeLegacyV5UnifiedSig = [&](const ReconGeometry &g, const QString &backendName) -> QString {
                bool allOk = false;
                const QString cDig = computeOrderedProjectionContentDigest(oInfo, g, &allOk);
                QCryptographicHash h(QCryptographicHash::Sha256);
                auto addDbl = [&](double v) {
                    const qint64 scaled = static_cast<qint64>(std::llround(v * 1e6));
                    h.addData(QByteArrayView(reinterpret_cast<const char *>(&scaled), sizeof(scaled)));
                };
                auto addInt = [&](int v) {
                    const qint32 iv = static_cast<qint32>(v);
                    h.addData(QByteArrayView(reinterpret_cast<const char *>(&iv), sizeof(iv)));
                };
                auto fieldDig = [](const std::vector<float> &fld) -> QString {
                    QCryptographicHash fh(QCryptographicHash::Sha256);
                    const std::uint64_t cnt = static_cast<std::uint64_t>(fld.size());
                    fh.addData(QByteArrayView(reinterpret_cast<const char *>(&cnt), sizeof(cnt)));
                    for (float raw : fld) {
                        float v = std::isfinite(raw) ? raw : 0.0f;
                        if (v == 0.0f) v = 0.0f;
                        fh.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
                    }
                    return QString::fromLatin1(fh.result().toHex());
                };
                auto angDig = [](const std::vector<double> &angs) -> QString {
                    QCryptographicHash ah(QCryptographicHash::Sha256);
                    const std::uint64_t cnt = static_cast<std::uint64_t>(angs.size());
                    ah.addData(QByteArrayView(reinterpret_cast<const char *>(&cnt), sizeof(cnt)));
                    for (double a : angs) {
                        const qint64 sc = static_cast<qint64>(std::llround(a * 1e6));
                        ah.addData(QByteArrayView(reinterpret_cast<const char *>(&sc), sizeof(sc)));
                    }
                    return QString::fromLatin1(ah.result().toHex());
                };
                hashStr(h, QStringLiteral("CTStudioUnifiedReconJobV5"));
                addInt(static_cast<int>(g.modality));
                hashStr(h, backendName);
                hashStr(h, QDir::cleanPath(oInfo.directory));
                addInt(static_cast<int>(oInfo.format));
                addInt(static_cast<int>(oInfo.framePaths.size()));
                addInt(allOk ? 1 : 0);
                hashStr(h, cDig);
                addInt(static_cast<int>(oInfo.frameMappings.size()));
                addInt(g.detRows); addInt(g.detCols);
                addDbl(g.pixelWidthMm); addDbl(g.pixelHeightMm);
                addDbl(g.voxelWidthMm); addDbl(g.voxelHeightMm);
                addDbl(g.sodMm); addDbl(g.sddMm);
                addInt(static_cast<int>(g.centerPolicy));
                addDbl(g.uCorPx); addDbl(g.vCenterPx);
                addDbl(g.detectorTiltDeg); addDbl(g.detectorOffsetMm);
                addInt(g.offsetScan ? 1 : 0);
                addInt(g.txOffset.enabled ? 1 : 0);
                addDbl(g.txOffset.txCenterMm); addDbl(g.txOffset.txActualMm);
                addInt(g.txOffset.txSignToDetectorU);
                addInt(g.txOffset.txSignAppliedInOutputCoords ? 1 : 0);
                addInt(g.txOffset.detectorFlipX ? 1 : 0);
                addInt(static_cast<int>(g.shortScanMode));
                addInt(static_cast<int>(g.filterKernel));
                addInt(static_cast<int>(g.projectorModel));
                addInt(static_cast<int>(g.rotationDir));
                addInt(g.verticalFlip ? 1 : 0);
                addDbl(g.startAngleDeg); addDbl(g.angularSpanDeg);
                hashStr(h, angDig(g.effectiveAnglesDeg()));
                addDbl(g.pitchMmPerTurn); addDbl(g.turns);
                addInt(g.projsPerTurn); addInt(g.totalFrames);
                addInt(static_cast<int>(g.helicalDir));
                addInt(g.rebinRows); addDbl(g.tdSmooth);
                addInt(g.rawHeaderBytes); addInt(static_cast<int>(g.rawPixelType));
                addInt(g.rawBigEndian ? 1 : 0); addInt(g.forceRawBinary ? 1 : 0);
                addInt(static_cast<int>(g.fanDetectorType));
                addInt(static_cast<int>(g.fanInputLayout));
                addInt(static_cast<int>(g.clTrajectoryMode));
                addDbl(g.clTiltAngleDeg);
                addInt(static_cast<int>(g.clAlgorithm));
                addInt(g.clIterations); addInt(g.clSubsets); addDbl(g.clTvStrength);
                addInt(static_cast<int>(g.modularPoses.size()));
                addInt(static_cast<int>(g.darkFlat.darkMode));
                hashStr(h, g.darkFlat.darkExternalPath.trimmed());
                addDbl(g.darkFlat.darkFixedValue);
                hashStr(h, fieldDig({}));
                addInt(static_cast<int>(g.darkFlat.airMode));
                addInt(g.darkFlat.airFrameStart); addInt(g.darkFlat.airFrameEnd);
                hashStr(h, g.darkFlat.airExternalPath.trimmed());
                addDbl(g.darkFlat.airFixedValue);
                addInt(g.darkFlat.perViewAirDriftNorm ? 1 : 0);
                addInt(g.darkFlat.airBorderWidthPx);
                hashStr(h, fieldDig(air));
                addInt(g.artifacts.ring.enabled ? 1 : 0);
                addInt(static_cast<int>(g.artifacts.ring.method));
                addDbl(g.artifacts.ring.strength); addInt(g.artifacts.ring.radiusPx); addInt(g.artifacts.ring.iterations);
                addInt(g.artifacts.bhc.enabled ? 1 : 0);
                addInt(static_cast<int>(g.artifacts.bhc.method));
                addInt(static_cast<int>(g.artifacts.bhc.preset));
                addDbl(g.artifacts.bhc.strengthPct);
                addDbl(g.artifacts.bhc.polyCoeffs[0]); addDbl(g.artifacts.bhc.polyCoeffs[1]); addDbl(g.artifacts.bhc.polyCoeffs[2]);
                addInt(g.artifacts.bhc.dualAutoThreshold ? 1 : 0);
                addDbl(g.artifacts.bhc.dualHighDensityThreshold); addInt(g.artifacts.bhc.dualIterations);
                addInt(g.artifacts.mar.enabled ? 1 : 0);
                addInt(static_cast<int>(g.artifacts.mar.method));
                addInt(g.artifacts.mar.autoThreshold ? 1 : 0);
                addDbl(g.artifacts.mar.metalThreshold); addDbl(g.artifacts.mar.strengthPct); addInt(g.artifacts.mar.dilationPx);
                addDbl(offRoi.xMinMm); addDbl(offRoi.xMaxMm);
                addDbl(offRoi.yMinMm); addDbl(offRoi.yMaxMm);
                addDbl(offRoi.zMinMm); addDbl(offRoi.zMaxMm);
                addInt(offRoi.nx(g.voxelWidthMm)); addInt(offRoi.ny(g.voxelWidthMm)); addInt(offRoi.nz(g.voxelHeightMm));
                hashStr(h, eo.filePrefix);
                addInt(static_cast<int>(eo.bitDepth));
                addInt(eo.autoEstimateWindow ? 1 : 0);
                return QString::fromLatin1(h.result().toHex());
            };

            // Verify BHC-OFF offline V5 signature is byte-for-byte compatible, while BHC-ON diverges!
            EXPECT_EQ(computeLegacyV5UnifiedSig(gOff, b1.backendUsed),
                      computeUnifiedReconJobSignature(oInfo, gOff, offRoi, {}, air, eo, b1.backendUsed))
                << "Offline V5 BHC-OFF jobSignature must remain byte-for-byte compatible";
            const QString legacyBhcV5Sig = computeLegacyV5UnifiedSig(gOffBhc0, b1.backendUsed);
            const QString curBhcSig = computeUnifiedReconJobSignature(oInfo, gOffBhc0, offRoi, {}, air, eo, b1.backendUsed);
            EXPECT_NE(legacyBhcV5Sig, curBhcSig)
                << "Offline BHC-ON jobSignature must diverge from legacy V5 to prevent mixed-BHC slab reuse";

            // Stamp exact legacy V5 jobSignature into recon_metadata.json -> MUST reject!
            const QString metaPath = QDir(offOut).filePath(QStringLiteral("recon_metadata.json"));
            QFile mf(metaPath);
            ASSERT_TRUE(mf.open(QIODevice::ReadOnly));
            QJsonObject mObj = QJsonDocument::fromJson(mf.readAll()).object();
            mf.close();
            mObj.insert(QStringLiteral("jobSignature"), legacyBhcV5Sig);
            const QByteArray legacyMetaBytes = QJsonDocument(mObj).toJson(QJsonDocument::Indented);
            ASSERT_TRUE(mf.open(QIODevice::WriteOnly | QIODevice::Truncate));
            mf.write(legacyMetaBytes);
            mf.close();

            const auto bLeg = cpuLeap.reconstructVolumeBatch(oInfo, gOffBhc0, offRoi, {}, air, eo, HardwareProfile::CpuOnly, {}, nullptr, nullptr);
            EXPECT_FALSE(bLeg.ok) << "Offline LEAP resume must reject legacy V5 BHC-enabled jobSignature";
            QFile mfAfter(metaPath);
            ASSERT_TRUE(mfAfter.open(QIODevice::ReadOnly));
            EXPECT_EQ(mfAfter.readAll(), legacyMetaBytes) << "Rejected offline resume must leave metadata untouched";

            // Offline BHC-OFF resumes cleanly with exact legacy V5 signature
            const QString offOutNoBhc = tmp.filePath(QStringLiteral("off_cbct_nobhc"));
            ReconExportOptions eoOff = eo;
            eoOff.outputDir = offOutNoBhc;
            const auto bOff1 = cpuLeap.reconstructVolumeBatch(oInfo, gOff, offRoi, {}, air, eoOff, HardwareProfile::CpuOnly, {}, nullptr, nullptr);
            ASSERT_TRUE(bOff1.ok) << bOff1.errorText.toStdString();
            const auto bOff2 = cpuLeap.reconstructVolumeBatch(oInfo, gOff, offRoi, {}, air, eoOff, HardwareProfile::CpuOnly, {}, nullptr, nullptr);
            ASSERT_TRUE(bOff2.ok) << bOff2.errorText.toStdString();
            EXPECT_EQ(bOff2.slicesSkipped, oNz);
        }
    }
}

TEST(CtReconStreaming, NonV1NativeHelicalLegacyDisabledBhcResumeCompatMatrix) {
    // Reproduces the 5 non-V1 NativeKatsevichCpu V4 resume cases (64 frames 32x24, 2 turns,
    // voxel 0.5 mm, 8x8x6 Float32, slabNz=2, skipExistingSlabs=true):
    //   1) BHC OFF + retained SteelCopper 80%  -> legacy V4 compatible (skip 6/6 + partial 2/4 resume, exact match)
    //   2) BHC OFF + retained PlasticComposite 25% -> legacy V4 compatible (skip 6/6, exact match)
    //   3) BHC OFF + None 0%                   -> legacy V4 compatible (skip 6/6)
    //   4) BHC ON  + SteelCopper 80%           -> legacy V4 compatible (skip 6/6)
    //   5) BHC ON  + SteelCopper manual 0%     -> MUST reject (legacy applied 80%, new applies 0%; metadata untouched)
    //   6) Guard: legacy BHC ON 80% resumed with BHC OFF SteelCopper 80% -> MUST reject (never cross enabled/disabled)
    QTemporaryDir tmp;
    ASSERT_TRUE(tmp.isValid());
    const QString projDir = tmp.filePath(QStringLiteral("hel_nonv1_raw"));
    ASSERT_TRUE(QDir().mkpath(projDir));

    constexpr int detCols = 32, detRows = 24, totalFrames = 64, projsPerTurn = 32;
    constexpr double sod = 200.0, sdd = 400.0, psize = 1.0, vox = 0.5, pitch = 6.0;
    const std::size_t frameN = static_cast<std::size_t>(detRows) * detCols;
    const double uMid = 0.5 * (detCols - 1), vMid = 0.5 * (detRows - 1);
    const double dzStep = pitch / static_cast<double>(projsPerTurn);

    struct Sphere { double cx, cy, cz, r, mu; };
    const std::vector<Sphere> spheres = {{-0.8, 0.5, 0.0, 1.4, 0.45}, {0.9, -0.6, 0.0, 0.8, 0.30}};
    auto rayChord = [](double ox, double oy, double oz, double dx, double dy, double dz, const Sphere &s) -> double {
        const double ex = ox - s.cx, ey = oy - s.cy, ez = oz - s.cz;
        const double b = ex * dx + ey * dy + ez * dz;
        const double c = ex * ex + ey * ey + ez * ez - s.r * s.r;
        const double disc = b * b - c;
        return (disc > 0.0) ? (2.0 * std::sqrt(disc)) : 0.0;
    };

    ReconDatasetInfo info;
    info.valid = true;
    info.directory = projDir;
    info.format = helical::ProjectionFormat::RawBinary;
    for (int k = 0; k < totalFrames; ++k) {
        const double angRad = (360.0 * static_cast<double>(k) / static_cast<double>(projsPerTurn)) * kPi / 180.0;
        const double zSrc = (static_cast<double>(k) - 0.5 * static_cast<double>(totalFrames - 1)) * dzStep;
        const double ca = std::cos(angRad), sa = std::sin(angRad);
        const double sx = sod * ca, sy = sod * sa;
        std::vector<float> raw(frameN, 1.0f);
        for (int r = 0; r < detRows; ++r) {
            const double dv = (static_cast<double>(r) - vMid) * psize;
            for (int c = 0; c < detCols; ++c) {
                const double du = (static_cast<double>(c) - uMid) * psize;
                const double px = (sod - sdd) * ca - du * sa, py = (sod - sdd) * sa + du * ca, pz = zSrc + dv;
                double rx = px - sx, ry = py - sy, rz = pz - zSrc;
                const double rn = std::sqrt(rx * rx + ry * ry + rz * rz);
                rx /= rn; ry /= rn; rz /= rn;
                double li = 0.0;
                for (const auto &sp : spheres) li += sp.mu * rayChord(sx, sy, zSrc, rx, ry, rz, sp);
                raw[static_cast<std::size_t>(r) * detCols + c] = static_cast<float>(std::exp(-li));
            }
        }
        const QString fpath = QDir(projDir).filePath(QStringLiteral("proj_%1.raw").arg(k, 4, 10, QLatin1Char('0')));
        QFile f(fpath);
        ASSERT_TRUE(f.open(QIODevice::WriteOnly));
        ASSERT_EQ(f.write(reinterpret_cast<const char *>(raw.data()), static_cast<qint64>(frameN * sizeof(float))),
                  static_cast<qint64>(frameN * sizeof(float)));
        f.close();
        info.framePaths.push_back(fpath);
    }

    ReconGeometry baseG;
    baseG.modality = ReconModality::Helical;
    baseG.sodMm = sod; baseG.sddMm = sdd;
    baseG.detRows = detRows; baseG.detCols = detCols;
    baseG.pixelWidthMm = psize; baseG.pixelHeightMm = psize;
    baseG.voxelWidthMm = vox; baseG.voxelHeightMm = vox;
    baseG.uCorPx = uMid; baseG.vCenterPx = vMid;
    baseG.pitchMmPerTurn = pitch; baseG.turns = 2.0;
    baseG.projsPerTurn = projsPerTurn; baseG.totalFrames = totalFrames;
    baseG.rotationDir = RotationDirection::Clockwise;
    baseG.helicalDir = HelicalDirection::Upward;
    baseG.verticalFlip = false;
    baseG.forceRawBinary = true; baseG.rawHeaderBytes = 0;
    baseG.rawPixelType = helical::RawProjectionPixelType::Float32;
    baseG.darkFlat.airMode = helical::AirFieldMode::FixedScalar;
    baseG.darkFlat.airFixedValue = 1.0;

    const ReconRoiBox roi{-2.0, 2.0, -2.0, 2.0, -1.5, 1.5}; // 8x8x6
    ASSERT_EQ(roi.nx(vox), 8);
    ASSERT_EQ(roi.ny(vox), 8);
    ASSERT_EQ(roi.nz(vox), 6);
    const std::vector<float> air(frameN, 1.0f);
    HardwareOverrides ov;
    ov.overrideSlabNz = true;
    ov.slabNz = 2;

    auto makeExp = [&](const QString &dir) {
        ReconExportOptions e;
        e.outputDir = dir;
        e.bitDepth = OutputBitDepth::Float32;
        e.autoEstimateWindow = false;
        e.skipExistingSlabs = true;
        e.writeMetadataJson = true;
        return e;
    };

    // Export as exact pre-2622e4f3 (bdda95ea) NativeKatsevichCpu using resolveLegacyDisabledBhcPolyCoeffs
    auto exportAsLegacy = [&](const ReconGeometry &g, const QString &outDir) -> ReconBatchResult {
        ReconGeometry legG = g;
        resolveLegacyDisabledBhcPolyCoeffs(legG.artifacts.bhc, legG.artifacts.bhc.polyCoeffs);
        return helical::reconstructVolumeBatch(
            info.toHelicalScanInfo(), legG.toHelicalParams(), roi.toHelicalRoi(),
            air, makeExp(outDir).toHelicalExport(), HardwareProfile::CpuOnly, ov, nullptr, nullptr);
    };

    auto be = createReconBackend(ReconModality::Helical, ReconBackendKind::NativeKatsevichCpu);
    ASSERT_TRUE(be != nullptr);

    auto loadAllSlices = [&](const QString &dir, const QString &prefix) -> std::vector<float> {
        std::vector<float> all;
        all.reserve(6 * 8 * 8);
        for (int iz = 0; iz < 6; ++iz) {
            const QString p = QDir(dir).filePath(QStringLiteral("%1%2.tiff").arg(prefix).arg(iz, 5, 10, QLatin1Char('0')));
            io::LoadedCtImage img; QString err;
            EXPECT_TRUE(io::loadCtImageFile(p, &img, &err, -1, io::ImageDecodeOptions::forBatch())) << err.toStdString();
            if (!img.native) return {};
            const auto *base = static_cast<const std::uint8_t *>(img.native->nativeDataPtr());
            const std::size_t stride = img.native->nativeRowStrideBytes();
            for (int r = 0; r < img.native->height; ++r) {
                const auto *row = reinterpret_cast<const float *>(base + static_cast<std::size_t>(r) * stride);
                all.insert(all.end(), row, row + img.native->width);
            }
        }
        return all;
    };

    // Fresh new-version BHC-OFF baseline
    const QString freshOffDir = tmp.filePath(QStringLiteral("fresh_off"));
    const auto rFreshOff = be->reconstructVolumeBatch(info, baseG, roi, {}, air, makeExp(freshOffDir),
                                                      HardwareProfile::CpuOnly, ov, nullptr, nullptr);
    ASSERT_TRUE(rFreshOff.ok) << rFreshOff.errorText.toStdString();
    const std::vector<float> freshOffVol = loadAllSlices(freshOffDir, QStringLiteral("slice_"));
    ASSERT_EQ(freshOffVol.size(), 6u * 8u * 8u);

    // Group 1: BHC OFF + retained SteelCopper 80% -> legacy V4 compatible (full skip 6 + partial 2/4 resume)
    {
        ReconGeometry g = baseG;
        g.artifacts.bhc.enabled = false;
        g.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
        applyBhcMaterialPreset(&g.artifacts.bhc, BhcMaterialPreset::SteelCopper);
        const QString outDir = tmp.filePath(QStringLiteral("g1_off_steel80"));
        const auto leg = exportAsLegacy(g, outDir);
        ASSERT_TRUE(leg.ok) << leg.errorText.toStdString();
        EXPECT_EQ(loadAllSlices(outDir, QStringLiteral("slice_")), freshOffVol);

        const auto res = be->reconstructVolumeBatch(info, g, roi, {}, air, makeExp(outDir),
                                                    HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_TRUE(res.ok) << res.errorText.toStdString();
        EXPECT_EQ(res.slicesWritten, 0);
        EXPECT_EQ(res.slicesSkipped, 6);

        // Partial resume (delete slices 2..5) must keep slices 0..1 and recompute 2..5 identically
        for (int iz = 2; iz < 6; ++iz) {
            ASSERT_TRUE(QFile::remove(QDir(outDir).filePath(QStringLiteral("slice_%1.tiff").arg(iz, 5, 10, QLatin1Char('0')))));
        }
        const auto part = be->reconstructVolumeBatch(info, g, roi, {}, air, makeExp(outDir),
                                                     HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_TRUE(part.ok) << part.errorText.toStdString();
        EXPECT_EQ(part.slicesWritten, 4);
        EXPECT_EQ(part.slicesSkipped, 2);
        EXPECT_EQ(loadAllSlices(outDir, QStringLiteral("slice_")), freshOffVol);
    }

    // Group 2: BHC OFF + retained PlasticComposite 25% -> legacy V4 compatible (full skip 6)
    {
        ReconGeometry g = baseG;
        g.artifacts.bhc.enabled = false;
        g.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
        applyBhcMaterialPreset(&g.artifacts.bhc, BhcMaterialPreset::PlasticComposite);
        const QString outDir = tmp.filePath(QStringLiteral("g2_off_plastic25"));
        ASSERT_TRUE(exportAsLegacy(g, outDir).ok);
        EXPECT_EQ(loadAllSlices(outDir, QStringLiteral("slice_")), freshOffVol);

        const auto res = be->reconstructVolumeBatch(info, g, roi, {}, air, makeExp(outDir),
                                                    HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_TRUE(res.ok) << res.errorText.toStdString();
        EXPECT_EQ(res.slicesWritten, 0);
        EXPECT_EQ(res.slicesSkipped, 6);
    }

    // Group 3: BHC OFF + None 0% -> compatible (full skip 6)
    {
        ReconGeometry g = baseG;
        g.artifacts.bhc.enabled = false;
        g.artifacts.bhc.preset = BhcMaterialPreset::None;
        g.artifacts.bhc.strengthPct = 0.0;
        const QString outDir = tmp.filePath(QStringLiteral("g3_off_none"));
        ASSERT_TRUE(exportAsLegacy(g, outDir).ok);
        const auto res = be->reconstructVolumeBatch(info, g, roi, {}, air, makeExp(outDir),
                                                    HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_TRUE(res.ok) << res.errorText.toStdString();
        EXPECT_EQ(res.slicesWritten, 0);
        EXPECT_EQ(res.slicesSkipped, 6);
    }

    // Group 4 & Group 6: BHC ON + SteelCopper 80% -> same-setting resumes (skip 6); cross-state BHC OFF MUST reject!
    {
        ReconGeometry gOn = baseG;
        gOn.artifacts.bhc.enabled = true;
        gOn.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
        applyBhcMaterialPreset(&gOn.artifacts.bhc, BhcMaterialPreset::SteelCopper);
        const QString outDir = tmp.filePath(QStringLiteral("g4_on_steel80"));
        ASSERT_TRUE(exportAsLegacy(gOn, outDir).ok);

        const auto resSame = be->reconstructVolumeBatch(info, gOn, roi, {}, air, makeExp(outDir),
                                                        HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_TRUE(resSame.ok) << resSame.errorText.toStdString();
        EXPECT_EQ(resSame.slicesWritten, 0);
        EXPECT_EQ(resSame.slicesSkipped, 6);

        // Group 6 safety guard: flipping BHC OFF while keeping SteelCopper 80% MUST NOT reuse BHC-ON output!
        ReconGeometry gOffSamePreset = gOn;
        gOffSamePreset.artifacts.bhc.enabled = false;
        const auto resCross = be->reconstructVolumeBatch(info, gOffSamePreset, roi, {}, air, makeExp(outDir),
                                                         HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_FALSE(resCross.ok) << "Legacy disabled-BHC fallback must NEVER accept BHC-enabled metadata";
        EXPECT_EQ(resCross.slicesWritten, 0);
        EXPECT_EQ(resCross.slicesSkipped, 0);
    }

    // Group 5: BHC ON + SteelCopper + manual 0% -> MUST reject (legacy ran 80%, new runs 0%)!
    {
        ReconGeometry gOnZero = baseG;
        gOnZero.artifacts.bhc.enabled = true;
        gOnZero.artifacts.bhc.method = BeamHardeningMethod::SingleMaterialPoly;
        gOnZero.artifacts.bhc.preset = BhcMaterialPreset::SteelCopper;
        gOnZero.artifacts.bhc.strengthPct = 0.0;
        bhcStrengthToPolyCoeffs(0.0, gOnZero.artifacts.bhc.polyCoeffs);

        const QString outDir = tmp.filePath(QStringLiteral("g5_on_steel0"));
        ASSERT_TRUE(exportAsLegacy(gOnZero, outDir).ok);
        const std::vector<float> legacyVol = loadAllSlices(outDir, QStringLiteral("slice_"));
        float maxDiff = 0.0f;
        for (std::size_t i = 0; i < legacyVol.size(); ++i) maxDiff = std::max(maxDiff, std::abs(legacyVol[i] - freshOffVol[i]));
        EXPECT_GT(maxDiff, 1e-3f) << "Legacy SteelCopper+0% applied 80% BHC and must differ from 0% BHC";

        const QString metaPath = QDir(outDir).filePath(QStringLiteral("recon_metadata.json"));
        QFile mfBefore(metaPath);
        ASSERT_TRUE(mfBefore.open(QIODevice::ReadOnly));
        const QByteArray metaBytesBefore = mfBefore.readAll();
        mfBefore.close();

        const auto res = be->reconstructVolumeBatch(info, gOnZero, roi, {}, air, makeExp(outDir),
                                                    HardwareProfile::CpuOnly, ov, nullptr, nullptr);
        EXPECT_FALSE(res.ok) << "Enabled SteelCopper + manual 0% MUST reject legacy 80%-BHC V4 metadata";
        EXPECT_EQ(res.slicesWritten, 0);
        EXPECT_EQ(res.slicesSkipped, 0);

        QFile mfAfter(metaPath);
        ASSERT_TRUE(mfAfter.open(QIODevice::ReadOnly));
        EXPECT_EQ(mfAfter.readAll(), metaBytesBefore) << "Rejected resume must leave recon_metadata.json untouched";
    }
}

} // namespace ct::recon
