#include "processing/recon/HelicalIncrementalSession.h"
#include "processing/recon/LeapIncrementalSession.h"
#include "processing/recon/LeapReconBackend.h"
#include "processing/recon/ReconProjectionSource.h"
#include "processing/recon/ReconSessionTypes.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QTemporaryDir>

#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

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
                                                         bool omitTrailingNewline = false) {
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

} // namespace ct::recon
