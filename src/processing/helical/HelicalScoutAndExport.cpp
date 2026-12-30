#include "processing/helical/HelicalDatasetIO.h"

#include "io/CtImageCodec.h"

#include <QCryptographicHash>
#include <QDateTime>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QImage>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QSaveFile>
#include <QtEndian>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>
#include <thread>

namespace ct::helical {
namespace {

QString computeAirFieldDigest(const std::vector<float> &airField) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    const std::uint64_t count = static_cast<std::uint64_t>(airField.size());
    h.addData(QByteArrayView(reinterpret_cast<const char *>(&count), sizeof(count)));
    if (!airField.empty()) {
        // Sample deterministically across full detector (~4096 floats, <0.05 ms) + first/last pixels
        const std::size_t step = std::max<std::size_t>(1, airField.size() / 4096);
        for (std::size_t i = 0; i < airField.size(); i += step) {
            const float v = std::isfinite(airField[i]) ? airField[i] : 0.0f;
            h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v)));
        }
        const float tail = std::isfinite(airField.back()) ? airField.back() : 0.0f;
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&tail), sizeof(tail)));
    }
    return QString::fromLatin1(h.result().toHex());
}

} // namespace

bool validateAirFieldSize(const HelicalGeometryParams &params,
                          const std::vector<float> &airField,
                          QString *error) {
    if (params.detRows <= 0 || params.detCols <= 0) {
        if (error) *error = QStringLiteral("Invalid detector dimensions (%1x%2)").arg(params.detRows).arg(params.detCols);
        return false;
    }
    const std::uint64_t expected =
        static_cast<std::uint64_t>(params.detRows) * static_cast<std::uint64_t>(params.detCols);
    if (airField.size() != expected) {
        if (error) {
            *error = QStringLiteral("Air field size mismatch: expected %1 (%2x%3), got %4")
                         .arg(expected).arg(params.detRows).arg(params.detCols).arg(airField.size());
        }
        return false;
    }
    return true;
}

bool AirFieldCacheKey::operator==(const AirFieldCacheKey &o) const noexcept {
    if (valid != o.valid || !valid) return false;
    return directory == o.directory &&
           format == o.format &&
           frameCount == o.frameCount &&
           detRows == o.detRows &&
           detCols == o.detCols &&
           rawHeaderBytes == o.rawHeaderBytes &&
           rawPixelType == o.rawPixelType &&
           rawBigEndian == o.rawBigEndian &&
           forceRawBinary == o.forceRawBinary &&
           airMode == o.airMode &&
           airFrameStart == o.airFrameStart &&
           airFrameEnd == o.airFrameEnd &&
           airExternalPath == o.airExternalPath &&
           airExternalSize == o.airExternalSize &&
           airExternalMtimeMs == o.airExternalMtimeMs &&
           std::abs(airFixedValue - o.airFixedValue) <= 1e-6;
}

AirFieldCacheKey makeAirFieldCacheKey(const DatasetScanInfo &info, const HelicalGeometryParams &params) {
    AirFieldCacheKey k;
    k.valid = info.valid && params.detRows > 0 && params.detCols > 0;
    k.directory = QDir::cleanPath(info.directory);
    k.format = info.format;
    k.frameCount = static_cast<int>(info.framePaths.size());
    k.detRows = params.detRows;
    k.detCols = params.detCols;
    k.rawHeaderBytes = params.rawHeaderBytes;
    k.rawPixelType = params.rawPixelType;
    k.rawBigEndian = params.rawBigEndian;
    k.forceRawBinary = params.forceRawBinary;
    k.airMode = params.airMode;
    k.airFrameStart = params.airFrameStart;
    k.airFrameEnd = params.airFrameEnd;
    k.airExternalPath = params.airExternalPath.trimmed();
    if (params.airMode == AirFieldMode::ExternalFile && !k.airExternalPath.isEmpty()) {
        const QFileInfo fi(k.airExternalPath);
        if (fi.exists()) {
            k.airExternalSize = fi.size();
            k.airExternalMtimeMs = fi.lastModified().toMSecsSinceEpoch();
        }
    }
    k.airFixedValue = params.airFixedValue;
    return k;
}

bool ensureAirField(const DatasetScanInfo &info,
                    const HelicalGeometryParams &params,
                    AirFieldCache *cache,
                    QString *error,
                    bool *wasRecomputed) {
    if (!cache) {
        if (error) *error = QStringLiteral("Null air field cache");
        return false;
    }
    const AirFieldCacheKey targetKey = makeAirFieldCacheKey(info, params);
    const std::uint64_t expected = (params.detRows > 0 && params.detCols > 0)
        ? (static_cast<std::uint64_t>(params.detRows) * static_cast<std::uint64_t>(params.detCols))
        : 0ULL;
    if (targetKey.valid && cache->key == targetKey && cache->pixels.size() == expected) {
        if (wasRecomputed) *wasRecomputed = false;
        return true;
    }
    std::vector<float> fresh;
    QString summary;
    if (!estimateAirField(info, params, &fresh, &summary, error)) {
        return false;
    }
    if (!validateAirFieldSize(params, fresh, error)) {
        return false;
    }
    cache->key = targetKey;
    cache->pixels = std::move(fresh);
    cache->summary = summary;
    if (wasRecomputed) *wasRecomputed = true;
    return true;
}

QString computeHelicalProjectionContentDigest(const DatasetScanInfo &info, int totalFrames,
                                              bool *outAllReadable,
                                              std::vector<CommittedSliceRecord> *outFrameRecords) {
    const int nFiles = std::min<int>(
        std::max(0, totalFrames > 0 ? totalFrames : static_cast<int>(info.framePaths.size())),
        static_cast<int>(info.framePaths.size()));
    bool allOk = (nFiles > 0);
    if (outFrameRecords) outFrameRecords->assign(static_cast<std::size_t>(nFiles), CommittedSliceRecord{});
    QCryptographicHash h(QCryptographicHash::Sha256);
    auto addStr = [&](const QString &s) {
        const QByteArray utf = s.toUtf8();
        const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
        if (!utf.isEmpty()) h.addData(utf);
    };
    auto addI64 = [&](qint64 v) { h.addData(QByteArrayView(reinterpret_cast<const char *>(&v), sizeof(v))); };
    auto addF64 = [&](double v) {
        if (v == 0.0) v = 0.0;
        std::uint64_t bits = 0;
        std::memcpy(&bits, &v, sizeof(bits));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&bits), sizeof(bits)));
    };
    addStr(QStringLiteral("CTStudioHelicalProjectionContentV1"));
    addI64(nFiles);
    for (int i = 0; i < nFiles; ++i) {
        const QString &path = info.framePaths[i];
        addI64(i);
        addStr(QFileInfo(path).fileName());
        CommittedSliceRecord rec;
        if (computeSliceFileRecord(path, &rec)) {
            addI64(1);
            addI64(rec.byteSize);
            addStr(rec.sha256);
            if (outFrameRecords) (*outFrameRecords)[static_cast<std::size_t>(i)] = std::move(rec);
        } else {
            allOk = false;
            addI64(0);
            addStr(path);
        }
        const bool hasMap = (static_cast<std::size_t>(i) < info.frameMappings.size());
        addI64((hasMap && info.frameMappings[static_cast<std::size_t>(i)].mapped) ? 1 : 0);
        if (hasMap && info.frameMappings[static_cast<std::size_t>(i)].mapped) {
            addF64(info.frameMappings[static_cast<std::size_t>(i)].slope);
            addF64(info.frameMappings[static_cast<std::size_t>(i)].intercept);
        }
    }
    if (outAllReadable) *outAllReadable = allOk;
    return allOk ? QString::fromLatin1(h.result().toHex()) : QString();
}

QString computeReconJobSignatureFromDigest(const DatasetScanInfo &info, const HelicalGeometryParams &params,
                                           const HelicalRoiBox &roi, const std::vector<float> &airField,
                                           const HelicalExportOptions &exportOpts, bool allReadable,
                                           const QString &contentDigest) {
    QCryptographicHash h(QCryptographicHash::Sha256);
    auto addStr = [&](const QString &s) {
        const QByteArray utf = s.toUtf8();
        const std::uint32_t len = static_cast<std::uint32_t>(utf.size());
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&len), sizeof(len)));
        h.addData(utf);
    };
    auto addDbl = [&](double v) {
        const qint64 scaled = static_cast<qint64>(std::llround(v * 1e6));
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&scaled), sizeof(scaled)));
    };
    auto addInt = [&](int v) {
        const qint32 iv = static_cast<qint32>(v);
        h.addData(QByteArrayView(reinterpret_cast<const char *>(&iv), sizeof(iv)));
    };

    addStr(QStringLiteral("CTStudioHelicalReconJobV4"));
    addStr(QDir::cleanPath(info.directory));
    addInt(static_cast<int>(info.format));
    addInt(static_cast<int>(info.framePaths.size()));
    addInt(allReadable ? 1 : 0);
    addStr(contentDigest);
    addInt(static_cast<int>(info.frameMappings.size()));
    for (const auto &fm : info.frameMappings) {
        addInt(fm.mapped ? 1 : 0);
        addDbl(fm.slope);
        addDbl(fm.intercept);
    }

    addInt(params.detRows);
    addInt(params.detCols);
    addDbl(params.pixelSizeMm);
    addDbl(params.voxelSizeMm);
    addDbl(params.sodMm);
    addDbl(params.sddMm);
    addDbl(params.pitchMmPerTurn);
    addDbl(params.turns);
    addInt(params.projsPerTurn);
    addInt(params.totalFrames);
    addDbl(params.uCorPx);
    addDbl(params.effectiveVCenterPx());
    addInt(static_cast<int>(params.rotationDir));
    addInt(static_cast<int>(params.helicalDir));
    addInt(params.verticalFlip ? 1 : 0);
    addInt(params.rebinRows);
    addDbl(params.tdSmooth);
    addInt(params.rawHeaderBytes);
    addInt(static_cast<int>(params.rawPixelType));
    addInt(params.rawBigEndian ? 1 : 0);
    addInt(params.forceRawBinary ? 1 : 0);
    addInt(params.ringRemovalEnabled ? 1 : 0);
    addDbl(params.ringRemovalStrength);
    addInt(params.ringRemovalRadiusPx);
    addInt(params.bhcEnabled ? 1 : 0);
    addDbl(params.bhcPolyCoeffs[0]);
    addDbl(params.bhcPolyCoeffs[1]);
    addDbl(params.bhcPolyCoeffs[2]);

    addInt(static_cast<int>(params.airMode));
    addInt(params.airFrameStart);
    addInt(params.airFrameEnd);
    addStr(params.airExternalPath.trimmed());
    addDbl(params.airFixedValue);
    addInt(params.perViewAirDriftNorm ? 1 : 0);
    addInt(params.airBorderWidthPx);
    addStr(computeAirFieldDigest(airField));

    addDbl(roi.xMinMm);
    addDbl(roi.xMaxMm);
    addDbl(roi.yMinMm);
    addDbl(roi.yMaxMm);
    addDbl(roi.zMinMm);
    addDbl(roi.zMaxMm);
    addInt(roi.nx(params.voxelSizeMm));
    addInt(roi.ny(params.voxelSizeMm));
    addInt(roi.nz(params.voxelSizeMm));

    addStr(exportOpts.filePrefix);
    addInt(static_cast<int>(exportOpts.bitDepth));
    addInt(exportOpts.autoEstimateWindow ? 1 : 0);
    if (exportOpts.bitDepth == OutputBitDepth::UInt16 && !exportOpts.autoEstimateWindow) {
        addDbl(static_cast<double>(exportOpts.floatMin));
        addDbl(static_cast<double>(exportOpts.floatMax));
    }
    return QString::fromLatin1(h.result().toHex());
}

QString computeReconJobSignature(const DatasetScanInfo &info,
                                 const HelicalGeometryParams &params,
                                 const HelicalRoiBox &roi,
                                 const std::vector<float> &airField,
                                 const HelicalExportOptions &exportOpts) {
    bool allReadable = false;
    const QString digest = computeHelicalProjectionContentDigest(info, params.totalFrames, &allReadable);
    return computeReconJobSignatureFromDigest(info, params, roi, airField, exportOpts, allReadable, digest);
}

bool verifyResumeCompatibility(const QString &outputDir, const DatasetScanInfo &info,
                               const HelicalGeometryParams &params, const HelicalRoiBox &roi,
                               const std::vector<float> &airField, const HelicalExportOptions &exportOpts,
                               bool *hasMatchingMetadata, float *savedFloatMin, float *savedFloatMax,
                               QString *error, OfflineSlabLedger *outLedger, QString *outContentDigest,
                               QString *outJobSignature, std::vector<CommittedSliceRecord> *outFrameRecords) {
    if (hasMatchingMetadata) *hasMatchingMetadata = false;
    const QDir dir(outputDir);
    if (!dir.exists()) return true;

    const QString metaPath = dir.filePath(QStringLiteral("recon_metadata.json"));
    const QStringList existingSlices =
        dir.entryList(QStringList{exportOpts.filePrefix + QStringLiteral("*.tiff"),
                                  exportOpts.filePrefix + QStringLiteral("*.tif")},
                      QDir::Files | QDir::Readable);
    const bool hasMeta = QFileInfo::exists(metaPath);
    if (!hasMeta && existingSlices.isEmpty()) return true;

    if (!hasMeta) {
        if (error) {
            *error = QStringLiteral(
                "Resume rejected: output directory already contains %1 slice file(s) without recon_metadata.json. "
                "Select a new output directory or disable 'Skip existing slabs'.")
                         .arg(existingSlices.size());
        }
        return false;
    }

    QFile mf(metaPath);
    if (!mf.open(QIODevice::ReadOnly)) {
        if (error) {
            *error = QStringLiteral("Resume rejected: unable to read existing recon_metadata.json in %1").arg(outputDir);
        }
        return false;
    }
    const QJsonDocument doc = QJsonDocument::fromJson(mf.readAll());
    if (!doc.isObject()) {
        if (error) {
            *error = QStringLiteral("Resume rejected: existing recon_metadata.json is invalid JSON.");
        }
        return false;
    }

    const QJsonObject obj = doc.object();
    bool allReadable = false;
    std::vector<CommittedSliceRecord> frameRecs;
    const QString expectedContentDigest = computeHelicalProjectionContentDigest(info, params.totalFrames, &allReadable, &frameRecs);
    const QString savedContentDigest = obj.value(QStringLiteral("projectionContentDigest")).toString().trimmed().toLower();
    const QString expectedSig =
        computeReconJobSignatureFromDigest(info, params, roi, airField, exportOpts, allReadable, expectedContentDigest);
    const QString savedSig = obj.value(QStringLiteral("jobSignature")).toString();
    const int expectedBitDepth = (exportOpts.bitDepth == OutputBitDepth::UInt16) ? 16 : 32;
    const int expectedNx = roi.nx(params.voxelSizeMm);
    const int expectedNy = roi.ny(params.voxelSizeMm);
    const int expectedNz = roi.nz(params.voxelSizeMm);

    OfflineSlabLedger parsedLedger;
    const bool hasValidLedger = parseOfflineSlabLedgerFromJson(obj, &parsedLedger);
    const bool contentMatches = allReadable && expectedContentDigest.size() == 64 &&
                                savedContentDigest.size() == 64 && (savedContentDigest == expectedContentDigest);
    QString matchedSig = expectedSig;
    bool sigMatches = !savedSig.isEmpty() && (savedSig == expectedSig);
    if (!sigMatches && !savedSig.isEmpty() && !params.bhcEnabled && params.hasLegacyDisabledBhcPolyCoeffs) {
        HelicalGeometryParams legacyParams = params;
        legacyParams.bhcEnabled = false;
        for (int i = 0; i < 3; ++i) legacyParams.bhcPolyCoeffs[i] = params.legacyDisabledBhcPolyCoeffs[i];
        const QString legacyOffSig = computeReconJobSignatureFromDigest(
            info, legacyParams, roi, airField, exportOpts, allReadable, expectedContentDigest);
        if (savedSig == legacyOffSig) { sigMatches = true; matchedSig = legacyOffSig; }
    }
    const bool dimsMatch = obj.value(QStringLiteral("sliceWidth")).toInt(-1) == expectedNx &&
                           obj.value(QStringLiteral("sliceHeight")).toInt(-1) == expectedNy &&
                           obj.value(QStringLiteral("totalSlices")).toInt(-1) == expectedNz &&
                           obj.value(QStringLiteral("bitDepth")).toInt(-1) == expectedBitDepth;
    if (!hasValidLedger || !contentMatches || !sigMatches || !dimsMatch) {
        if (error) {
            *error = QStringLiteral(
                "Resume rejected: existing recon_metadata.json in %1 lacks valid slab ownership ledger or does not match current source/geometry/COR/ROI/air/bit-depth/window settings. "
                "Use a new output directory or disable 'Skip existing slabs'.")
                         .arg(outputDir);
        }
        return false;
    }

    if (exportOpts.bitDepth == OutputBitDepth::UInt16) {
        const float fMin = static_cast<float>(obj.value(QStringLiteral("floatMin")).toDouble(0.0));
        const float fMax = static_cast<float>(obj.value(QStringLiteral("floatMax")).toDouble(0.0));
        if (!exportOpts.autoEstimateWindow) {
            if (std::abs(fMin - exportOpts.floatMin) > 1e-5f || std::abs(fMax - exportOpts.floatMax) > 1e-5f) {
                if (error) {
                    *error = QStringLiteral(
                        "Resume rejected: 16-bit mapping window changed (existing [%1, %2] vs current [%3, %4]). "
                        "Use a new output directory or disable 'Skip existing slabs'.")
                                 .arg(fMin).arg(fMax).arg(exportOpts.floatMin).arg(exportOpts.floatMax);
                }
                return false;
            }
        }
        if (savedFloatMin) *savedFloatMin = fMin;
        if (savedFloatMax) *savedFloatMax = fMax;
    }
    if (outLedger) *outLedger = std::move(parsedLedger);
    if (outContentDigest) *outContentDigest = expectedContentDigest;
    if (outJobSignature) *outJobSignature = matchedSig;
    if (outFrameRecords) *outFrameRecords = std::move(frameRecs);
    if (hasMatchingMetadata) *hasMatchingMetadata = true;
    return true;
}

OrthogonalScoutResult buildOrthogonalHelicalScouts(const DatasetScanInfo &info,
                                                   const HelicalGeometryParams &params,
                                                   const std::vector<float> &airField,
                                                   const std::atomic<bool> *cancelFlag) {
    OrthogonalScoutResult res;
    if (!info.valid || params.detRows < 2 || params.detCols < 2 || params.projsPerTurn <= 0) {
        res.errorText = QStringLiteral("Invalid dataset or geometry parameters");
        return res;
    }
    if (!validateAirFieldSize(params, airField, &res.errorText)) {
        return res;
    }

    const double kRef = 0.5 * static_cast<double>(params.totalFrames);
    const double dzFrame = params.dzPerFrameMm();
    const double dirSign = (params.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
    const double zSpanLo = -0.5 * static_cast<double>(params.totalFrames) * dzFrame;
    const double zSpanHi = +0.5 * static_cast<double>(params.totalFrames) * dzFrame;
    const double mag = params.magnification();
    const double detWidthIso = static_cast<double>(params.detCols) * params.pixelSizeMm / mag;

    res.uMinMm = -0.5 * detWidthIso;
    res.uMaxMm = +0.5 * detWidthIso;
    res.zMinMm = zSpanLo;
    res.zMaxMm = zSpanHi;
    res.baseCorPx = params.uCorPx;
    res.isoMmPerDetPx = params.pixelSizeMm / std::max(1e-9, mag);
    res.rotationCcw = (params.rotationDir == RotationDirection::CounterClockwise);
    // Helical Katsevich convention: u = -X*sin(theta) + Y*cos(theta) => 0/+180 deg map to Y-Z, 90/+270 deg map to X-Z.
    res.shiftSignFront = res.rotationCcw ? -1.0 : +1.0;
    res.shiftSignBack = -res.shiftSignFront;
    res.shiftSignSidePrimary = res.rotationCcw ? +1.0 : -1.0;
    res.shiftSignSideOpposite = -res.shiftSignSidePrimary;
    res.frontPrimaryAngleDeg = 0;
    res.frontOppositeAngleDeg = 180;
    res.sidePrimaryAngleDeg = 90;
    res.sideOppositeAngleDeg = 270;

    // Helical PI-complete valid Z range (matching DatasetScanInfo suggested safe Z bounds)
    const double halfFovEst = std::min(34.0, 0.46 * detWidthIso);
    const double halfFanRad = std::asin(std::clamp(halfFovEst / std::max(1.0, params.sodMm), 0.0, 0.95));
    const double piMarginFrames = (0.5 * 3.14159265358979323846 + halfFanRad) /
                                  (2.0 * 3.14159265358979323846) * static_cast<double>(params.projsPerTurn) + 20.0;
    const double halfTotalZ = 0.5 * (zSpanHi - zSpanLo);
    const double marginZ = std::min(halfTotalZ * 0.85, piMarginFrames * dzFrame);
    res.validZMinMm = zSpanLo + marginZ;
    res.validZMaxMm = zSpanHi - marginZ;

    res.width = 512;
    res.height = std::clamp(static_cast<int>(std::round((zSpanHi - zSpanLo) / detWidthIso * 512.0)), 384, 1400);
    res.mmPerPxU = (res.uMaxMm - res.uMinMm) / static_cast<double>(res.width);
    res.mmPerPxZ = (res.zMaxMm - res.zMinMm) / static_cast<double>(res.height);

    struct TurnFrame {
        int angleGroup = 0; // 0=0deg, 1=180deg, 2=90deg, 3=270deg
        int k = 0;
        bool flipHoriz = false;
        double zSrcMm = 0.0;
        std::vector<float> att;
    };

    const bool ccw = res.rotationCcw;
    const double angleFracs[4] = {0.0, 0.5, 0.25, 0.75};
    const bool flipFlags[4] = {ccw, !ccw, !ccw, ccw};

    // Align cardinal frame indices strictly to `kRef - 0.5` (matching computeViewPose angle origin
    // `angle = (k + 0.5 - kRef) * deltaS`) so odd-turn and fractional-turn scans never flip 180 deg!
    const double ppt = static_cast<double>(std::max(1, params.projsPerTurn));
    const int mLo = -static_cast<int>(std::ceil(kRef / ppt)) - 1;
    const int mHi = static_cast<int>(std::ceil((static_cast<double>(params.totalFrames) - kRef) / ppt)) + 1;

    std::vector<TurnFrame> jobs;
    for (int g = 0; g < 4; ++g) {
        for (int m = mLo; m <= mHi; ++m) {
            const int k = static_cast<int>(std::llround(kRef - 0.5 + (static_cast<double>(m) + angleFracs[g]) * ppt));
            if (k < 0 || k >= params.totalFrames) continue;
            TurnFrame tf;
            tf.angleGroup = g;
            tf.k = k;
            tf.flipHoriz = flipFlags[g];
            tf.zSrcMm = dirSign * (static_cast<double>(k) + 0.5 - kRef) * dzFrame;
            jobs.push_back(std::move(tf));
        }
    }
    if (jobs.empty()) {
        res.errorText = QStringLiteral("No cardinal projection frames found");
        return res;
    }

    // Parallel load + log-attenuation transform across all 4 cardinal angles (~20 frames in <0.4s)
    const int maxBw = std::max(1, params.detCols / 8);
    const int bw = std::clamp(params.airBorderWidthPx, std::min(4, maxBw), maxBw);
    std::atomic<std::size_t> nextJob{0};
    std::atomic<bool> failed{false};
    std::mutex errMu;
    const int nThreads = std::clamp(static_cast<int>(std::thread::hardware_concurrency()) / 2, 2, 6);
    std::vector<std::thread> pool;
    pool.reserve(static_cast<std::size_t>(nThreads));
    for (int th = 0; th < nThreads; ++th) {
        pool.emplace_back([&]() {
            std::vector<float> raw;
            while (!failed.load()) {
                if (cancelFlag && cancelFlag->load()) {
                    failed.store(true);
                    return;
                }
                const std::size_t idx = nextJob.fetch_add(1);
                if (idx >= jobs.size()) break;
                auto &tf = jobs[idx];
                QString err;
                if (!loadProjectionFloat32(info, params, tf.k, &raw, &err)) {
                    std::lock_guard<std::mutex> lk(errMu);
                    if (res.errorText.isEmpty()) res.errorText = err;
                    failed.store(true);
                    return;
                }
                double driftSum = 0.0;
                std::size_t driftCnt = 0;
                if (params.perViewAirDriftNorm) {
                    for (int r = 0; r < params.detRows; r += 4) {
                        const std::size_t rowOff = static_cast<std::size_t>(r) * params.detCols;
                        for (int c = 0; c < bw; ++c) {
                            driftSum += raw[rowOff + c] / std::max(1.0f, airField[rowOff + c]);
                            driftSum += raw[rowOff + (params.detCols - 1 - c)] /
                                        std::max(1.0f, airField[rowOff + (params.detCols - 1 - c)]);
                            driftCnt += 2;
                        }
                    }
                }
                const float drift = (driftCnt > 0 && driftSum > 1e-4 * static_cast<double>(driftCnt))
                                        ? static_cast<float>(driftSum / static_cast<double>(driftCnt))
                                        : 1.0f;

                tf.att.resize(raw.size());
                for (int r = 0; r < params.detRows; ++r) {
                    const int srcR = params.verticalFlip ? (params.detRows - 1 - r) : r;
                    const std::size_t dstOff = static_cast<std::size_t>(r) * params.detCols;
                    const std::size_t srcOff = static_cast<std::size_t>(srcR) * params.detCols;
                    for (int c = 0; c < params.detCols; ++c) {
                        const int srcC = tf.flipHoriz ? (params.detCols - 1 - c) : c;
                        const float ratio = std::clamp(raw[srcOff + srcC] / (std::max(1.0f, airField[srcOff + srcC]) * drift),
                                                       1e-4f, 2.0f);
                        tf.att[dstOff + c] = -std::log(ratio);
                    }
                }
            }
        });
    }
    for (auto &t : pool) t.join();
    if (failed.load()) {
        if (res.errorText.isEmpty()) res.errorText = QStringLiteral("Canceled");
        return res;
    }

    std::vector<const TurnFrame *> groups[4];
    for (const auto &tf : jobs) groups[tf.angleGroup].push_back(&tf);
    if (groups[0].empty() || groups[2].empty()) {
        res.errorText = QStringLiteral("Insufficient cardinal angles for orthogonal scouts");
        return res;
    }

    auto stitchRadiogram = [&](const std::vector<const TurnFrame *> &frames, bool flipCor, std::vector<float> &outImg) {
        outImg.assign(static_cast<std::size_t>(res.width) * res.height, 0.0f);
        if (frames.empty()) return;
        const double corCol = flipCor ? (static_cast<double>(params.detCols - 1) - params.uCorPx) : params.uCorPx;
        const double midRow = params.effectiveVCenterPx();

        for (int iy = 0; iy < res.height; ++iy) {
            const double zMm = res.zMaxMm - (static_cast<double>(iy) + 0.5) * res.mmPerPxZ;
            const TurnFrame *best = frames.front();
            double bestDist = std::abs(zMm - best->zSrcMm);
            for (const TurnFrame *tf : frames) {
                const double d = std::abs(zMm - tf->zSrcMm);
                if (d < bestDist) {
                    bestDist = d;
                    best = tf;
                }
            }
            const double rowF = (zMm - best->zSrcMm) * mag / params.pixelSizeMm + midRow;
            if (rowF < 0.0 || rowF > static_cast<double>(params.detRows - 1)) continue;
            const int r0 = std::clamp(static_cast<int>(std::floor(rowF)), 0, params.detRows - 2);
            const float rf = static_cast<float>(std::clamp(rowF - r0, 0.0, 1.0));
            const float *p0 = best->att.data() + static_cast<std::size_t>(r0) * params.detCols;
            const float *p1 = best->att.data() + static_cast<std::size_t>(r0 + 1) * params.detCols;
            float *dstRow = outImg.data() + static_cast<std::size_t>(iy) * res.width;

            for (int ix = 0; ix < res.width; ++ix) {
                const double uIsoMm = res.uMinMm + (static_cast<double>(ix) + 0.5) * res.mmPerPxU;
                const double colF = uIsoMm * mag / params.pixelSizeMm + corCol;
                if (colF < 0.0 || colF > static_cast<double>(params.detCols - 1)) continue;
                const int c0 = std::clamp(static_cast<int>(std::floor(colF)), 0, params.detCols - 2);
                const float cf = static_cast<float>(std::clamp(colF - c0, 0.0, 1.0));
                const float v0 = p0[c0] * (1.0f - cf) + p0[c0 + 1] * cf;
                const float v1 = p1[c0] * (1.0f - cf) + p1[c0 + 1] * cf;
                dstRow[ix] = v0 * (1.0f - rf) + v1 * rf;
            }
        }
    };

    stitchRadiogram(groups[0], flipFlags[0], res.front0Deg);
    stitchRadiogram(groups[1], flipFlags[1], res.back180Deg);
    stitchRadiogram(groups[2], flipFlags[2], res.side90Deg);
    stitchRadiogram(groups[3], flipFlags[3], res.side270Deg);
    res.ok = true;
    return res;
}

bool saveSliceTiffUInt16(const QString &path,
                         const float *pixels,
                         int width,
                         int height,
                         float floatMin,
                         float floatMax,
                         double voxelSizeMm,
                         QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QImage img(width, height, QImage::Format_Grayscale16);
    if (img.isNull()) {
        if (error) *error = QStringLiteral("Failed to allocate 16-bit QImage");
        return false;
    }
    const float invSpan = (floatMax > floatMin) ? (65535.0f / (floatMax - floatMin)) : 1.0f;
    for (int y = 0; y < height; ++y) {
        const float *src = pixels + static_cast<std::size_t>(y) * width;
        auto *dst = reinterpret_cast<quint16 *>(img.scanLine(y));
        for (int x = 0; x < width; ++x) {
            const float scaled = (src[x] - floatMin) * invSpan;
            const float clamped = std::clamp(scaled, 0.0f, 65535.0f);
            dst[x] = static_cast<quint16>(clamped + 0.5f);
        }
    }
    io::SaveLosslessTiffOptions opts;
    opts.validBits = 16;
    opts.pixelSpacingMm = voxelSizeMm;
    return io::saveLosslessTiffFile(path, img, opts, error);
}

bool saveSliceTiffUInt16Raw(const QString &path,
                            const std::uint16_t *pixels,
                            int width,
                            int height,
                            double voxelSizeMm,
                            QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QImage img(width, height, QImage::Format_Grayscale16);
    if (img.isNull()) {
        if (error) *error = QStringLiteral("Failed to allocate 16-bit QImage");
        return false;
    }
    const std::size_t rowBytes = static_cast<std::size_t>(width) * sizeof(std::uint16_t);
    for (int y = 0; y < height; ++y) {
        std::memcpy(img.scanLine(y), pixels + static_cast<std::size_t>(y) * width, rowBytes);
    }
    io::SaveLosslessTiffOptions opts;
    opts.validBits = 16;
    opts.pixelSpacingMm = voxelSizeMm;
    return io::saveLosslessTiffFile(path, img, opts, error);
}

bool saveSliceTiffFloat32(const QString &path,
                          const float *pixels,
                          int width,
                          int height,
                          double voxelSizeMm,
                          QString *error) {
    if (!pixels || width <= 0 || height <= 0) return false;
    QSaveFile f(path);
    if (!f.open(QIODevice::WriteOnly)) {
        if (error) *error = QStringLiteral("Failed to open %1 for writing").arg(path);
        return false;
    }

    constexpr std::uint16_t kNumTags = 10;
    const std::uint32_t ifdOffset = 8;
    const std::uint32_t dataOffset = ifdOffset + 2 + kNumTags * 12 + 4;
    const std::uint32_t stripBytes =
        static_cast<std::uint32_t>(static_cast<std::size_t>(width) * height * sizeof(float));

    QByteArray hdr;
    hdr.reserve(static_cast<int>(dataOffset));
    auto putU16 = [&](std::uint16_t v) {
        std::uint16_t le = qToLittleEndian<quint16>(v);
        hdr.append(reinterpret_cast<const char *>(&le), 2);
    };
    auto putU32 = [&](std::uint32_t v) {
        std::uint32_t le = qToLittleEndian<quint32>(v);
        hdr.append(reinterpret_cast<const char *>(&le), 4);
    };
    auto putTag = [&](std::uint16_t tag, std::uint16_t type, std::uint32_t cnt, std::uint32_t val) {
        putU16(tag);
        putU16(type);
        putU32(cnt);
        putU32(val);
    };

    hdr.append("II", 2);
    putU16(42);
    putU32(ifdOffset);
    putU16(kNumTags);
    putTag(256, 4, 1, static_cast<std::uint32_t>(width));
    putTag(257, 4, 1, static_cast<std::uint32_t>(height));
    putTag(258, 3, 1, 32);
    putTag(259, 3, 1, 1);
    putTag(262, 3, 1, 1);
    putTag(273, 4, 1, dataOffset);
    putTag(277, 3, 1, 1);
    putTag(278, 4, 1, static_cast<std::uint32_t>(height));
    putTag(279, 4, 1, stripBytes);
    putTag(339, 3, 1, 3);
    putU32(0);
    (void)voxelSizeMm;

    if (f.write(hdr) != hdr.size() ||
        f.write(reinterpret_cast<const char *>(pixels), stripBytes) != static_cast<qint64>(stripBytes) ||
        !f.commit()) {
        if (error) *error = QStringLiteral("Failed writing float32 TIFF %1").arg(path);
        return false;
    }
    return true;
}

QJsonObject buildReconMetadataJsonObject(const DatasetScanInfo &info, const HelicalGeometryParams &params,
                                         const HelicalRoiBox &roi, const std::vector<float> &airField,
                                         const HelicalExportOptions &exportOpts, const HardwareSchedule &schedule,
                                         float usedFloatMin, float usedFloatMax, int totalSlices,
                                         const QString &precomputedContentDigest, const QString &precomputedJobSignature) {
    bool allReadable = !precomputedContentDigest.isEmpty();
    const QString contentDigest = precomputedContentDigest.isEmpty()
                                      ? computeHelicalProjectionContentDigest(info, params.totalFrames, &allReadable)
                                      : precomputedContentDigest;
    const QString jobSig = precomputedJobSignature.isEmpty()
                               ? computeReconJobSignatureFromDigest(info, params, roi, airField, exportOpts, allReadable, contentDigest)
                               : precomputedJobSignature;
    QJsonObject obj;
    obj.insert(QStringLiteral("schemaVersion"), 4);
    obj.insert(QStringLiteral("projectionContentDigest"), contentDigest);
    obj.insert(QStringLiteral("jobSignature"), jobSig);
    obj.insert(QStringLiteral("airFieldHash"), computeAirFieldDigest(airField));
    obj.insert(QStringLiteral("algorithm"), QStringLiteral("Native Katsevich Exact Helical CT (CTStudio)"));
    obj.insert(QStringLiteral("inputDir"), info.directory);
    obj.insert(QStringLiteral("outputDir"), exportOpts.outputDir);
    obj.insert(QStringLiteral("filePrefix"), exportOpts.filePrefix);
    obj.insert(QStringLiteral("detRows"), params.detRows);
    obj.insert(QStringLiteral("detCols"), params.detCols);
    obj.insert(QStringLiteral("pixelSizeMm"), params.pixelSizeMm);
    obj.insert(QStringLiteral("voxelSizeMm"), params.voxelSizeMm);
    obj.insert(QStringLiteral("sodMm"), params.sodMm);
    obj.insert(QStringLiteral("sddMm"), params.sddMm);
    obj.insert(QStringLiteral("pitchMmPerTurn"), params.pitchMmPerTurn);
    obj.insert(QStringLiteral("projsPerTurn"), params.projsPerTurn);
    obj.insert(QStringLiteral("totalFrames"), params.totalFrames);
    obj.insert(QStringLiteral("uCorPx"), params.uCorPx);
    obj.insert(QStringLiteral("vCenterPx"), params.effectiveVCenterPx());
    obj.insert(QStringLiteral("rotationClockwise"), params.rotationDir == RotationDirection::Clockwise);
    obj.insert(QStringLiteral("helicalUpward"), params.helicalDir == HelicalDirection::Upward);
    obj.insert(QStringLiteral("verticalFlip"), params.verticalFlip);
    obj.insert(QStringLiteral("rebinRows"), params.rebinRows);
    obj.insert(QStringLiteral("tdSmooth"), params.tdSmooth);
    obj.insert(QStringLiteral("airMode"), static_cast<int>(params.airMode));
    obj.insert(QStringLiteral("airFrameStart"), params.airFrameStart);
    obj.insert(QStringLiteral("airFrameEnd"), params.airFrameEnd);
    obj.insert(QStringLiteral("airExternalPath"), params.airExternalPath);
    obj.insert(QStringLiteral("airFixedValue"), params.airFixedValue);
    obj.insert(QStringLiteral("perViewAirDriftNorm"), params.perViewAirDriftNorm);
    obj.insert(QStringLiteral("airBorderWidthPx"), params.airBorderWidthPx);
    obj.insert(QStringLiteral("roiXMm"), QJsonArray{roi.xMinMm, roi.xMaxMm});
    obj.insert(QStringLiteral("roiYMm"), QJsonArray{roi.yMinMm, roi.yMaxMm});
    obj.insert(QStringLiteral("roiZMm"), QJsonArray{roi.zMinMm, roi.zMaxMm});
    obj.insert(QStringLiteral("sliceWidth"), roi.nx(params.voxelSizeMm));
    obj.insert(QStringLiteral("sliceHeight"), roi.ny(params.voxelSizeMm));
    obj.insert(QStringLiteral("totalSlices"), totalSlices);
    obj.insert(QStringLiteral("bitDepth"), exportOpts.bitDepth == OutputBitDepth::UInt16 ? 16 : 32);
    obj.insert(QStringLiteral("autoEstimateWindow"), exportOpts.autoEstimateWindow);
    obj.insert(QStringLiteral("floatMin"), static_cast<double>(usedFloatMin));
    obj.insert(QStringLiteral("floatMax"), static_cast<double>(usedFloatMax));
    obj.insert(QStringLiteral("hardwareSchedule"), schedule.summaryText);
    return obj;
}

bool writeReconMetadataJson(const QString &path, const DatasetScanInfo &info, const HelicalGeometryParams &params,
                            const HelicalRoiBox &roi, const std::vector<float> &airField,
                            const HelicalExportOptions &exportOpts, const HardwareSchedule &schedule,
                            float usedFloatMin, float usedFloatMax, int totalSlices, QString *error,
                            const OfflineSlabLedger *ledger, const QString &precomputedContentDigest,
                            const QString &precomputedJobSignature) {
    QJsonObject obj = buildReconMetadataJsonObject(info, params, roi, airField, exportOpts, schedule,
                                                   usedFloatMin, usedFloatMax, totalSlices,
                                                   precomputedContentDigest, precomputedJobSignature);
    OfflineSlabLedger eff = ledger ? *ledger : OfflineSlabLedger{generateOfflineRunGeneration(), {}};
    if (eff.runGeneration.isEmpty()) eff.runGeneration = generateOfflineRunGeneration();
    writeOfflineSlabLedgerToJson(&obj, eff);
    return writeMetadataJsonAtomic(path, obj, error);
}

} // namespace ct::helical
