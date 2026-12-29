#include "processing/recon/ReconProjectionSource.h"

#include "processing/helical/HelicalDatasetIO.h"
#include "processing/recon/HelicalTrajectoryValidation.h"
#include "processing/recon/ReconCoordTransform.h"
#include "processing/recon/ReconDatasetIO.h"

#include <QCryptographicHash>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>

#include <algorithm>
#include <cmath>
#include <limits>

namespace ct::recon {
namespace {

bool computeFileSha256AndSizeLocal(const QString &path, QString *outSha256, qint64 *outSize, QString *error) {
    QFile f(path);
    if (!f.open(QIODevice::ReadOnly)) {
        if (error) *error = QStringLiteral("Failed to open file: %1").arg(path);
        return false;
    }
    QCryptographicHash hash(QCryptographicHash::Sha256);
    qint64 total = 0;
    char buf[65536];
    while (!f.atEnd()) {
        const qint64 n = f.read(buf, sizeof(buf));
        if (n < 0) {
            if (error) *error = QStringLiteral("Failed reading file: %1").arg(path);
            return false;
        }
        if (n > 0) {
            hash.addData(QByteArrayView(buf, n));
            total += n;
        }
    }
    if (outSha256) *outSha256 = QString::fromLatin1(hash.result().toHex());
    if (outSize) *outSize = total;
    return true;
}

RawProjectionPixelType mapPixelFormatLocal(const QString &fmt) {
    const QString low = fmt.trimmed().toLower();
    if (low == QStringLiteral("float32") || low == QStringLiteral("f32")) return RawProjectionPixelType::Float32;
    if (low == QStringLiteral("int16") || low == QStringLiteral("i16")) return RawProjectionPixelType::Int16;
    if (low == QStringLiteral("uint32") || low == QStringLiteral("u32")) return RawProjectionPixelType::UInt32;
    return RawProjectionPixelType::UInt16;
}

SessionRunState parseFinalStateLocal(const QString &s) {
    const QString low = s.trimmed().toLower();
    if (low == QStringLiteral("completed")) return SessionRunState::Completed;
    if (low == QStringLiteral("aborted")) return SessionRunState::Aborted;
    if (low == QStringLiteral("failed")) return SessionRunState::Failed;
    if (low == QStringLiteral("conflict")) return SessionRunState::Conflict;
    return SessionRunState::Active;
}

} // namespace

QString poseSourceToString(PoseSource s) {
    switch (s) {
    case PoseSource::Measured: return QStringLiteral("Measured");
    case PoseSource::Interpolated: return QStringLiteral("Interpolated");
    case PoseSource::Estimated: return QStringLiteral("Estimated");
    case PoseSource::Unknown:
    default: return QStringLiteral("Unknown");
    }
}

PoseSource poseSourceFromString(const QString &s) {
    const QString low = s.trimmed().toLower();
    if (low == QStringLiteral("measured")) return PoseSource::Measured;
    if (low == QStringLiteral("interpolated")) return PoseSource::Interpolated;
    if (low == QStringLiteral("estimated")) return PoseSource::Estimated;
    return PoseSource::Unknown;
}

QString intensityDomainToString(IntensityDomain d) {
    switch (d) {
    case IntensityDomain::CorrectedCounts: return QStringLiteral("CorrectedCounts");
    case IntensityDomain::NormalizedTransmission: return QStringLiteral("NormalizedTransmission");
    case IntensityDomain::LineIntegral: return QStringLiteral("LineIntegral");
    case IntensityDomain::RawCounts:
    default: return QStringLiteral("RawCounts");
    }
}

IntensityDomain intensityDomainFromString(const QString &s) {
    const QString low = s.trimmed().toLower();
    if (low == QStringLiteral("correctedcounts") || low == QStringLiteral("darkflatcorrected")) {
        return IntensityDomain::CorrectedCounts;
    }
    if (low == QStringLiteral("normalizedtransmission")) return IntensityDomain::NormalizedTransmission;
    if (low == QStringLiteral("lineintegral")) return IntensityDomain::LineIntegral;
    return IntensityDomain::RawCounts;
}

QString sessionRunStateToString(SessionRunState s) {
    switch (s) {
    case SessionRunState::WaitingForCalibrationScale: return QStringLiteral("WaitingForCalibrationScale");
    case SessionRunState::WaitingForCor: return QStringLiteral("WaitingForCor");
    case SessionRunState::MemoryInsufficient: return QStringLiteral("MemoryInsufficient");
    case SessionRunState::Active: return QStringLiteral("Active");
    case SessionRunState::Pausing: return QStringLiteral("Pausing");
    case SessionRunState::Paused: return QStringLiteral("Paused");
    case SessionRunState::Finalizing: return QStringLiteral("Finalizing");
    case SessionRunState::PendingRecompute: return QStringLiteral("PendingRecompute");
    case SessionRunState::Completed: return QStringLiteral("Completed");
    case SessionRunState::Aborted: return QStringLiteral("Aborted");
    case SessionRunState::Conflict: return QStringLiteral("Conflict");
    case SessionRunState::Failed: return QStringLiteral("Failed");
    case SessionRunState::Idle:
    default: return QStringLiteral("Idle");
    }
}

QString computeCanonicalCommittedIndexSha256(const std::vector<CommittedProjectionRecord> &records) {
    std::vector<const CommittedProjectionRecord *> sorted;
    sorted.reserve(records.size());
    for (const auto &r : records) sorted.push_back(&r);
    std::sort(sorted.begin(), sorted.end(), [](const CommittedProjectionRecord *a, const CommittedProjectionRecord *b) {
        return a->projectionIndex < b->projectionIndex;
    });
    QCryptographicHash hash(QCryptographicHash::Sha256);
    for (const auto *r : sorted) {
        const QString line = QStringLiteral("%1|%2|%3|%4|%5|%6|%7|%8|%9\n")
                                 .arg(r->projectionIndex)
                                 .arg(r->sha256.toLower())
                                 .arg(r->byteLength)
                                 .arg(r->cumulativeAngleDeg, 0, 'f', 6)
                                 .arg(r->szMm, 0, 'f', 6)
                                 .arg(r->dzMm, 0, 'f', 6)
                                 .arg(r->txMm, 0, 'f', 6)
                                 .arg(poseSourceToString(r->poseSource))
                                 .arg(r->poseTrusted ? 1 : 0);
        hash.addData(line.toUtf8());
    }
    return QString::fromLatin1(hash.result().toHex());
}

ReconGeometry ReconSessionHeader::toBaseReconGeometry() const {
    ReconGeometry g;
    g.modality = modality;
    g.sodMm = sodMm;
    g.sddMm = sddMm;
    g.pixelWidthMm = detector.pixelWidthMm;
    g.pixelHeightMm = detector.pixelHeightMm;
    g.detCols = detector.roiW;
    g.detRows = detector.roiH;
    g.totalFrames = plannedProjectionCount;
    g.projsPerTurn = (projsPerTurn > 0) ? projsPerTurn : plannedProjectionCount;
    g.startAngleDeg = plannedStartAngleDeg;
    g.angularSpanDeg = plannedAngularSpanDeg;
    g.rotationDir = rotationDir;
    g.verticalFlip = false; // v1 committed projections already reflect DetectorImageMap

    // Principal point + COR residual strictly separated from TX stage offset
    g.uCorPx = detector.effectiveCenterColPx();
    g.vCenterPx = detector.principalPointOutputY;
    g.detectorTiltDeg = detector.detectorTiltDeg;
    g.detectorOffsetMm = 0.0;
    g.txOffset = txOffset;
    g.offsetScan = (scanKind.compare(QStringLiteral("TxOffsetCBCT"), Qt::CaseInsensitive) == 0) ||
                   (txOffset.enabled && std::abs(txOffset.effectiveTauMm()) > 1e-4);

    if (sddMm > 1e-6 && sodMm > 1e-6) {
        const double mag = sodMm / sddMm;
        g.voxelWidthMm = g.pixelWidthMm * mag;
        g.voxelHeightMm = g.pixelHeightMm * mag;
    }

    g.pitchMmPerTurn = helical.plannedPitchMmPerTurn;
    g.turns = helical.plannedTurns;
    g.helicalDir = helical.helicalDir;

    g.rawHeaderBytes = headerBytes;
    g.rawPixelType = mapPixelFormatLocal(pixelType);
    g.rawBigEndian = bigEndian;
    g.forceRawBinary = (storageContainer.compare(QStringLiteral("raw"), Qt::CaseInsensitive) == 0);
    return g;
}

FinalManifestVerification CommittedStreamProjectionSource::verifyFinalManifestIntegrity(
    bool verifyImageFilesSha256) const {
    FinalManifestVerification out;
    if (!header_.valid) {
        out.errorText = QStringLiteral("Session source not open");
        return out;
    }
    if (watermark_.hasConflict) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = watermark_.conflictReason;
        return out;
    }

    const QString sessionPath = QDir(runDir_).filePath(QStringLiteral("scan_session.json"));
    qint64 sessSize = 0;
    if (!computeFileSha256AndSizeLocal(sessionPath, &out.computedSessionSha256, &sessSize, &out.errorText)) {
        out.finalState = SessionRunState::Failed;
        return out;
    }
    if (out.computedSessionSha256.compare(header_.rawSessionSha256, Qt::CaseInsensitive) != 0) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = QStringLiteral("scan_session.json changed on disk during session");
        return out;
    }

    std::vector<CommittedProjectionRecord> allRecs;
    allRecs.reserve(recordsByIndex_.size());
    for (const auto &kv : recordsByIndex_) allRecs.push_back(kv.second);
    out.computedCanonicalIndexSha256 = computeCanonicalCommittedIndexSha256(allRecs);

    const QString finalPath = QDir(runDir_).filePath(QStringLiteral("session_final.json"));
    if (!QFileInfo::exists(finalPath)) {
        out.finalState = SessionRunState::Active;
        out.errorText = QStringLiteral("session_final.json is not present yet");
        return out;
    }
    QFile ff(finalPath);
    if (!ff.open(QIODevice::ReadOnly)) {
        out.finalState = SessionRunState::Failed;
        out.errorText = QStringLiteral("Failed to open session_final.json");
        return out;
    }
    QJsonParseError pe;
    const QJsonDocument doc = QJsonDocument::fromJson(ff.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        out.finalState = SessionRunState::Failed;
        out.errorText = QStringLiteral("Malformed session_final.json: %1").arg(pe.errorString());
        return out;
    }
    const QJsonObject obj = doc.object();
    const QString finalRunId = obj.value(QStringLiteral("runId")).toString();
    out.finalState = parseFinalStateLocal(obj.value(QStringLiteral("status")).toString());
    if (finalRunId != header_.runId) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = QStringLiteral("session_final.json runId mismatch");
        return out;
    }
    if (out.finalState != SessionRunState::Completed) {
        out.ok = true;
        out.publishable = false;
        out.errorText = QStringLiteral("Session status is %1 (not publishable)")
                            .arg(sessionRunStateToString(out.finalState));
        return out;
    }

    // Independent cryptographic binding checks — NEVER trust obj["publishable"] blindly!
    const QString declSessionSha = obj.value(QStringLiteral("scanSessionSha256")).toString().trimmed().toLower();
    if (declSessionSha.size() != 64 || declSessionSha != out.computedSessionSha256.toLower()) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = QStringLiteral("session_final.json scanSessionSha256 does not match scan_session.json");
        return out;
    }
    const QString declLogSha = obj.value(QStringLiteral("committedLogSha256")).toString().trimmed().toLower();
    if (declLogSha.size() != 64 || declLogSha != out.computedCanonicalIndexSha256.toLower()) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = QStringLiteral("session_final.json committedLogSha256 does not match deduplicated committed index");
        return out;
    }
    if (watermark_.ignoredTrailingPartialLine) {
        out.finalState = SessionRunState::Conflict;
        out.errorText = QStringLiteral("Incomplete trailing line remains in projections.committed.jsonl at finalization");
        return out;
    }
    if (watermark_.committedContiguousCount != header_.plannedProjectionCount ||
        watermark_.committedUniqueCount != header_.plannedProjectionCount ||
        !watermark_.missingIndices.isEmpty()) {
        out.ok = true;
        out.publishable = false;
        out.errorText = QStringLiteral("Incomplete projections (%1/%2 contiguous) despite Completed manifest")
                            .arg(watermark_.committedContiguousCount)
                            .arg(header_.plannedProjectionCount);
        return out;
    }
    if (header_.txOffset.enabled && (header_.txPoseSource != PoseSource::Measured || !header_.txPoseTrusted)) {
        out.ok = true;
        out.publishable = false;
        out.errorText = QStringLiteral("TX offset pose is not Measured+Trusted; cannot publish official result");
        return out;
    }
    if (watermark_.untrustedPoseCount > 0 || watermark_.outOfTolerancePoseCount > 0) {
        out.ok = true;
        out.publishable = false;
        out.errorText = QStringLiteral("Untrusted (%1) or out-of-tolerance (%2) projection poses; cannot publish official result")
                            .arg(watermark_.untrustedPoseCount)
                            .arg(watermark_.outOfTolerancePoseCount);
        return out;
    }

    if (verifyImageFilesSha256) {
        for (const auto &kv : recordsByIndex_) {
            const CommittedProjectionRecord &r = kv.second;
            const QString absPath = QDir(runDir_).filePath(r.relativePath);
            QString actualSha;
            qint64 actualSize = 0;
            QString ioErr;
            if (!computeFileSha256AndSizeLocal(absPath, &actualSha, &actualSize, &ioErr)) {
                out.finalState = SessionRunState::Conflict;
                out.errorText = ioErr;
                return out;
            }
            if (actualSize != r.byteLength || actualSha.compare(r.sha256, Qt::CaseInsensitive) != 0) {
                out.finalState = SessionRunState::Conflict;
                out.errorText = QStringLiteral("Projection #%1 file integrity mismatch on disk").arg(r.projectionIndex);
                return out;
            }
        }
    }

    if (!header_.stationCalibrated) {
        out.ok = true;
        out.publishable = false;
        out.errorText = QStringLiteral(
            "Station is not calibrated (stationCalibrated=false); archive and image integrity verified, official publication blocked");
        return out;
    }

    out.ok = true;
    out.publishable = true;
    return out;
}

OfflineDatasetProjectionSource::OfflineDatasetProjectionSource(bool forceRawBinary,
                                                                   PrincipalPointResolutionMode ppMode)
    : forceRawBinary_(forceRawBinary), ppMode_(ppMode) {}

bool OfflineDatasetProjectionSource::open(const QString &runDir, QString *error) {
    v1Delegate_.reset();
    legacyInfo_ = {};
    legacyHeader_ = {};
    legacyWatermark_ = {};
    legacyRecords_.clear();

    if (CommittedStreamProjectionSource::isSessionV1Directory(runDir)) {
        auto del = std::make_unique<CommittedStreamProjectionSource>(ppMode_);
        if (!del->open(runDir, error)) return false;
        v1Delegate_ = std::move(del);
        return true;
    }

    legacyInfo_ = scanReconDataset(runDir, forceRawBinary_);
    if (!legacyInfo_.valid) {
        if (error) *error = legacyInfo_.errorText;
        return false;
    }
    const ReconGeometry &g = legacyInfo_.detectedGeometry;
    legacyHeader_.valid = true;
    legacyHeader_.schema = QStringLiteral("legacy-offline");
    legacyHeader_.schemaVersion = 0;
    legacyHeader_.runId = QFileInfo(runDir).fileName();
    legacyHeader_.modality = g.modality;
    legacyHeader_.runDir = legacyInfo_.directory;
    legacyHeader_.plannedProjectionCount = static_cast<int>(legacyInfo_.framePaths.size());
    legacyHeader_.projsPerTurn = g.projsPerTurn;
    legacyHeader_.plannedStartAngleDeg = g.startAngleDeg;
    legacyHeader_.plannedAngularSpanDeg = g.angularSpanDeg;
    legacyHeader_.rotationDir = g.rotationDir;
    legacyHeader_.sodMm = g.sodMm;
    legacyHeader_.sddMm = g.sddMm;
    legacyHeader_.txOffset = g.txOffset;
    if (legacyInfo_.acquisitionGeometry.present && legacyInfo_.acquisitionGeometry.valid) {
        legacyHeader_.detector = legacyInfo_.acquisitionGeometry.detector;
    } else {
        legacyHeader_.detector.hasAcquisitionGeometry = false;
        legacyHeader_.detector.rawWidth = g.detCols;
        legacyHeader_.detector.rawHeight = g.detRows;
        legacyHeader_.detector.roiW = g.detCols;
        legacyHeader_.detector.roiH = g.detRows;
        legacyHeader_.detector.pixelWidthMm = g.pixelWidthMm;
        legacyHeader_.detector.pixelHeightMm = g.pixelHeightMm;
        legacyHeader_.detector.principalPointOutputX = g.uCorPx;
        legacyHeader_.detector.principalPointOutputY = g.vCenterPx;
        legacyHeader_.detector.opticalPrincipalPointRawX = g.uCorPx;
        legacyHeader_.detector.opticalPrincipalPointRawY = g.vCenterPx;
        legacyHeader_.detector.detectorTiltDeg = g.detectorTiltDeg;
    }

    const std::vector<double> angles = g.effectiveAnglesDeg();
    legacyRecords_.reserve(static_cast<std::size_t>(legacyHeader_.plannedProjectionCount));
    for (int i = 0; i < legacyHeader_.plannedProjectionCount; ++i) {
        CommittedProjectionRecord r;
        r.runId = legacyHeader_.runId;
        r.projectionIndex = i + 1;
        r.sourceFrameFirst = i + 1;
        r.sourceFrameLast = i + 1;
        r.averagedFrames = 1;
        r.relativePath = legacyInfo_.framePaths[i];
        r.width = g.detCols;
        r.height = g.detRows;
        r.cumulativeAngleDeg = (i < static_cast<int>(angles.size())) ? angles[static_cast<std::size_t>(i)] : 0.0;
        r.poseSource = g.anglesDeg.empty() ? PoseSource::Estimated : PoseSource::Measured;
        r.poseTrusted = !g.anglesDeg.empty();
        legacyRecords_.push_back(std::move(r));
    }

    legacyWatermark_.plannedCount = legacyHeader_.plannedProjectionCount;
    legacyWatermark_.committedUniqueCount = legacyHeader_.plannedProjectionCount;
    legacyWatermark_.committedContiguousCount = legacyHeader_.plannedProjectionCount;
    legacyWatermark_.maxSeenIndex = legacyHeader_.plannedProjectionCount;
    legacyWatermark_.finalManifestPresent = true;
    legacyWatermark_.finalManifestState = SessionRunState::Completed;
    return true;
}

bool OfflineDatasetProjectionSource::refresh(ProjectionSourceWatermark *outWatermark, QString *error) {
    if (v1Delegate_) return v1Delegate_->refresh(outWatermark, error);
    if (outWatermark) *outWatermark = legacyWatermark_;
    return legacyHeader_.valid;
}

ReconSessionHeader OfflineDatasetProjectionSource::header() const {
    return v1Delegate_ ? v1Delegate_->header() : legacyHeader_;
}

ProjectionSourceWatermark OfflineDatasetProjectionSource::watermark() const {
    return v1Delegate_ ? v1Delegate_->watermark() : legacyWatermark_;
}

bool OfflineDatasetProjectionSource::readProjectionRecord(int projectionIndex1Based,
                                                          CommittedProjectionRecord *outRec,
                                                          QString *error) const {
    if (v1Delegate_) return v1Delegate_->readProjectionRecord(projectionIndex1Based, outRec, error);
    if (projectionIndex1Based < 1 || projectionIndex1Based > static_cast<int>(legacyRecords_.size())) {
        if (error) *error = QStringLiteral("Legacy projection index out of range");
        return false;
    }
    if (outRec) *outRec = legacyRecords_[static_cast<std::size_t>(projectionIndex1Based - 1)];
    return true;
}

bool OfflineDatasetProjectionSource::loadProjectionPixels(int projectionIndex1Based,
                                                          std::vector<float> *outPixels,
                                                          QString *error) const {
    if (v1Delegate_) return v1Delegate_->loadProjectionPixels(projectionIndex1Based, outPixels, error);
    helical::DatasetScanInfo hInfo;
    hInfo.valid = legacyInfo_.valid;
    hInfo.directory = legacyInfo_.directory;
    hInfo.format = legacyInfo_.format;
    hInfo.framePaths = legacyInfo_.framePaths;
    hInfo.frameMappings = legacyInfo_.frameMappings;
    return helical::loadProjectionFloat32(hInfo,
                                          legacyInfo_.detectedGeometry.toHelicalParams(),
                                          projectionIndex1Based - 1,
                                          outPixels,
                                          error);
}

bool OfflineDatasetProjectionSource::loadFrozenDarkField(std::vector<float> *outDark, QString *error) const {
    if (v1Delegate_) return v1Delegate_->loadFrozenDarkField(outDark, error);
    if (outDark) outDark->clear();
    return true;
}

bool OfflineDatasetProjectionSource::loadFrozenFlatField(std::vector<float> *outFlat, QString *error) const {
    if (v1Delegate_) return v1Delegate_->loadFrozenFlatField(outFlat, error);
    if (outFlat) outFlat->clear();
    return true;
}

FinalManifestVerification OfflineDatasetProjectionSource::verifyFinalManifestIntegrity(bool verifyImageFilesSha256) const {
    if (v1Delegate_) return v1Delegate_->verifyFinalManifestIntegrity(verifyImageFilesSha256);
    FinalManifestVerification v;
    v.ok = legacyHeader_.valid;
    v.publishable = legacyHeader_.valid;
    v.finalState = SessionRunState::Completed;
    return v;
}

bool evaluateOfficialPublishCoverage(const ReconSessionHeader &baseHeader,
                                     double lockedUCorPx,
                                     const ReconRoiBox &currentRoi,
                                     RoiValidReconCoverage *outCoverage,
                                     QString *outBlockReason,
                                     const IProjectionSource *source,
                                     double lockedVCenterPx,
                                     double effectiveVoxelHeightMm,
                                     bool allowZeroRayUncoveredSlices) {
    ReconSessionHeader evalHeader = baseHeader;
    if (std::isfinite(lockedUCorPx)) {
        evalHeader.detector.corResidualPx = lockedUCorPx - evalHeader.detector.principalPointOutputX;
    }
    if (std::isfinite(lockedVCenterPx)) {
        evalHeader.detector.principalPointOutputY = lockedVCenterPx;
    }
    RoiValidReconCoverage cov = computeRoiValidReconCoverage(evalHeader);
    auto finishFail = [&](const QString &reason) {
        if (outCoverage) *outCoverage = cov;
        if (outBlockReason) *outBlockReason = reason;
        return false;
    };

    if (!std::isfinite(currentRoi.xMinMm) || !std::isfinite(currentRoi.xMaxMm) ||
        !std::isfinite(currentRoi.yMinMm) || !std::isfinite(currentRoi.yMaxMm) ||
        !std::isfinite(currentRoi.zMinMm) || !std::isfinite(currentRoi.zMaxMm) ||
        currentRoi.widthMm() <= 0.0 || currentRoi.heightMm() <= 0.0 || currentRoi.depthMm() <= 0.0) {
        return finishFail(QStringLiteral("Invalid non-positive reconstruction ROI dimensions"));
    }
    if (!cov.rotationAxisInsideRoi || !cov.valid || cov.txOverlapPx <= 0.0 || cov.xyValidRadiusMm <= 0.0) {
        const QString reason = cov.warnings.isEmpty()
                                   ? QStringLiteral("Rotation axis outside projection ROI or zero valid reconstruction overlap")
                                   : cov.warnings.join(QStringLiteral("; "));
        return finishFail(reason);
    }
    const double tau = evalHeader.txOffset.effectiveTauMm();
    if (evalHeader.txOffset.enabled && std::abs(tau) > 1e-4 &&
        evalHeader.validationPolicy.minTxOverlapPx > 0.0 &&
        cov.txOverlapPx < evalHeader.validationPolicy.minTxOverlapPx) {
        return finishFail(QStringLiteral("TX overlap width (%1 px) is below configured minTxOverlapPx (%2 px)")
                              .arg(cov.txOverlapPx, 0, 'f', 3)
                              .arg(evalHeader.validationPolicy.minTxOverlapPx, 0, 'f', 3));
    }

    // Pure geometric intersection check between requested reconstruction box and the physically
    // ray-covered FOV (outermost XY cylinder and axial cone reach). Rejects completely disjoint
    // ROIs (which would otherwise publish all-zero volumes) without false-positives on air scans
    // or legitimate partial-overlap ROIs.
    const double rOuterMm = std::max(cov.xyValidRadiusMm, cov.xyExtendedRadiusMm);
    const double nearX = std::clamp(0.0, currentRoi.xMinMm, currentRoi.xMaxMm);
    const double nearY = std::clamp(0.0, currentRoi.yMinMm, currentRoi.yMaxMm);
    if (std::hypot(nearX, nearY) >= rOuterMm) {
        const QString msg = QStringLiteral("Requested reconstruction ROI XY [%1,%2]x[%3,%4] mm is completely outside imaged FOV radius %5 mm")
                                .arg(currentRoi.xMinMm, 0, 'f', 2).arg(currentRoi.xMaxMm, 0, 'f', 2)
                                .arg(currentRoi.yMinMm, 0, 'f', 2).arg(currentRoi.yMaxMm, 0, 'f', 2)
                                .arg(rOuterMm, 0, 'f', 2);
        cov.warnings.push_back(msg);
        return finishFail(msg);
    }

    const double sod = evalHeader.sodMm;
    const double sdd = evalHeader.sddMm;
    const double ph = evalHeader.detector.pixelHeightMm;
    const double v0 = evalHeader.detector.principalPointOutputY;
    // Bound axial cone reach by the maximum radial extent reachable INSIDE the requested XY box
    // (clamped to rOuterMm), using full detector outer-edge extent [-0.5, roiH-0.5] so no valid
    // boundary voxel is ever false-rejected while small near-axis out-of-cone boxes are blocked.
    const double boxMaxAbsX = std::max(std::abs(currentRoi.xMinMm), std::abs(currentRoi.xMaxMm));
    const double boxMaxAbsY = std::max(std::abs(currentRoi.yMinMm), std::abs(currentRoi.yMaxMm));
    const double rEffectiveMaxMm = std::min(rOuterMm, std::hypot(boxMaxAbsX, boxMaxAbsY));
    const double vMinEdgeMm = (-0.5 - v0) * ph;
    const double vMaxEdgeMm = (static_cast<double>(evalHeader.detector.roiH) - 0.5 - v0) * ph;
    const double maxScale = std::min(1.0, (sod + rEffectiveMaxMm) / std::max(1e-9, sdd));
    const double minScale = std::max(0.0, (sod - rEffectiveMaxMm) / std::max(1e-9, sdd));
    const double zConeMin = (vMinEdgeMm < 0.0) ? (vMinEdgeMm * maxScale) : (vMinEdgeMm * minScale);
    const double zConeMax = (vMaxEdgeMm > 0.0) ? (vMaxEdgeMm * maxScale) : (vMaxEdgeMm * minScale);
    double zReachMin = zConeMin;
    double zReachMax = zConeMax;
    if (evalHeader.modality == ReconModality::Helical && evalHeader.helical.enabled) {
        double zPlanMin = 0.0, zPlanMax = 0.0;
        evalHeader.helical.plannedObjectZBounds(evalHeader.plannedProjectionCount, evalHeader.projsPerTurn,
                                                &zPlanMin, &zPlanMax);
        cov.plannedHelicalZMinMm = zPlanMin;
        cov.plannedHelicalZMaxMm = zPlanMax;
        double activeZMin = zPlanMin;
        double activeZMax = zPlanMax;

        if (source && !source->isLegacyOfflineOnly() && evalHeader.plannedProjectionCount > 0) {
            std::vector<HelicalMeasuredSample> samples;
            samples.reserve(static_cast<std::size_t>(evalHeader.plannedProjectionCount));
            for (int idx = 1; idx <= evalHeader.plannedProjectionCount; ++idx) {
                CommittedProjectionRecord rec;
                QString recErr;
                if (!source->readProjectionRecord(idx, &rec, &recErr)) {
                    const QString msg = QStringLiteral("Failed to read committed projection #%1 for helical trajectory check: %2")
                                            .arg(idx).arg(recErr);
                    cov.warnings.push_back(msg);
                    return finishFail(msg);
                }
                if (!rec.isPoseOfficiallyTrusted() || !std::isfinite(rec.szMm)) {
                    const QString msg = QStringLiteral("Projection #%1 lacks a finite trusted measured SZ pose for official helical publish")
                                            .arg(idx);
                    cov.warnings.push_back(msg);
                    return finishFail(msg);
                }
                const double zObj = evalHeader.helical.sourceZFromSzMm(
                    rec.szMm, evalHeader.plannedProjectionCount, evalHeader.projsPerTurn);
                if (!std::isfinite(zObj)) {
                    const QString msg = QStringLiteral("Non-finite measured object Z computed for projection #%1").arg(idx);
                    cov.warnings.push_back(msg);
                    return finishFail(msg);
                }
                samples.push_back(HelicalMeasuredSample{idx, zObj, rec.cumulativeAngleDeg});
            }

            HelicalTrajectoryCheckInput checkIn;
            checkIn.plan = evalHeader.helical;
            checkIn.rotationDir = evalHeader.rotationDir;
            checkIn.plannedProjectionCount = evalHeader.plannedProjectionCount;
            checkIn.projsPerTurn = evalHeader.projsPerTurn;
            checkIn.plannedAngularSpanDeg = evalHeader.plannedAngularSpanDeg;
            checkIn.szDzSyncToleranceMm = evalHeader.validationPolicy.szDzSyncToleranceMm;
            checkIn.maxAllowedAngularGapDeg = evalHeader.validationPolicy.maxAllowedAngularGapDeg;
            checkIn.angleDeviationToleranceDeg = evalHeader.validationPolicy.angleDeviationToleranceDeg;
            checkIn.helicalLeadInMarginMm = cov.helicalLeadInMarginMm;
            checkIn.zConeMinMm = zConeMin;
            checkIn.zConeMaxMm = zConeMax;
            checkIn.roiZMinMm = currentRoi.zMinMm;
            checkIn.roiZMaxMm = currentRoi.zMaxMm;

            const HelicalTrajectoryCheckResult trajRes = validateMeasuredHelicalTrajectory(checkIn, samples);
            cov.hasMeasuredHelicalZ = true;
            cov.measuredHelicalZMinMm = trajRes.measuredZMinMm;
            cov.measuredHelicalZMaxMm = trajRes.measuredZMaxMm;
            cov.zValidMinMm = trajRes.validPiZMinMm;
            cov.zValidMaxMm = trajRes.validPiZMaxMm;
            activeZMin = trajRes.measuredZMinMm;
            activeZMax = trajRes.measuredZMaxMm;
            if (!trajRes.ok) {
                cov.warnings.push_back(trajRes.blockReason);
                return finishFail(trajRes.blockReason);
            }
        }
        zReachMin += activeZMin;
        zReachMax += activeZMax;
    } else if (source && !source->isLegacyOfflineOnly()) {
        // Independent final measured angular sequence, start-angle alignment, minimum coverage,
        // and planned-span consistency validation for Circular / TX CBCT across all COR modes.
        if (evalHeader.plannedProjectionCount < 2) {
            const QString msg = QStringLiteral(
                "CT official publish requires at least 2 projections (plannedProjectionCount=%1)")
                                    .arg(evalHeader.plannedProjectionCount);
            cov.warnings.push_back(msg);
            return finishFail(msg);
        }
        std::vector<double> angles(static_cast<std::size_t>(evalHeader.plannedProjectionCount), 0.0);
        for (int idx = 1; idx <= evalHeader.plannedProjectionCount; ++idx) {
            CommittedProjectionRecord rec;
            QString recErr;
            if (!source->readProjectionRecord(idx, &rec, &recErr)) {
                const QString msg = QStringLiteral("Failed to read committed projection #%1 for angular coverage check: %2")
                                        .arg(idx).arg(recErr);
                cov.warnings.push_back(msg);
                return finishFail(msg);
            }
            angles[static_cast<std::size_t>(idx - 1)] = rec.cumulativeAngleDeg;
        }
        const AngularCoverageReport angCov = evaluateMeasuredAngularCoverage(
            angles, evalHeader.rotationDir, evalHeader.plannedAngularSpanDeg,
            evalHeader.plannedProjectionCount, evalHeader.validationPolicy.maxAllowedAngularGapDeg);
        if (!angCov.validSequence) {
            const QString msg = QStringLiteral("Measured angular sequence invalid for official publish: %1")
                                    .arg(angCov.diagnosticReason);
            cov.warnings.push_back(msg);
            return finishFail(msg);
        }

        const double plannedSpanAbs = std::abs(evalHeader.plannedAngularSpanDeg);
        if (!std::isfinite(plannedSpanAbs) || plannedSpanAbs < 1.0) {
            const QString msg = QStringLiteral(
                "Invalid zero, near-zero, or non-finite plannedAngularSpanDeg (%1 deg) for official publish")
                                    .arg(evalHeader.plannedAngularSpanDeg, 0, 'f', 4);
            cov.warnings.push_back(msg);
            return finishFail(msg);
        }
        const double nominalStepDeg = plannedSpanAbs / static_cast<double>(std::max(1, evalHeader.plannedProjectionCount));

        // 1) First-frame start-angle circular consistency (allows exact full-turn equivalents +-360k, rejects real drift)
        const double startAngleDiffDeg = shortestCircularAngleDiffDeg(angles.front(), evalHeader.plannedStartAngleDeg);
        const double startAngleTolDeg = std::max({2.5 * nominalStepDeg, 5.0,
                                                  2.0 * std::max(0.0, evalHeader.validationPolicy.angleDeviationToleranceDeg)});
        if (std::abs(startAngleDiffDeg) > startAngleTolDeg) {
            const double alignedStart = alignStartAngleToFirstMeasuredTurnDeg(evalHeader.plannedStartAngleDeg, angles.front());
            const QString msg = QStringLiteral(
                "First-frame measured angle (%1 deg) deviates from plannedStartAngleDeg (%2 deg, nearest turn-equivalent %3 deg) "
                "by %4 deg (tolerance %5 deg)")
                                    .arg(angles.front(), 0, 'f', 2)
                                    .arg(evalHeader.plannedStartAngleDeg, 0, 'f', 2)
                                    .arg(alignedStart, 0, 'f', 2)
                                    .arg(startAngleDiffDeg, 0, 'f', 2)
                                    .arg(startAngleTolDeg, 0, 'f', 2);
            cov.warnings.push_back(msg);
            return finishFail(msg);
        }

        // 2) Minimum physically reconstructible angular coverage (TX 360 deg vs Circular 180+fan)
        const double minRequiredDeg = computeMinimumRequiredCircularSpanDeg(evalHeader);
        if (angCov.effectiveSpanDeg + 1e-3 < minRequiredDeg) {
            const QString msg = QStringLiteral(
                "Measured effective angular span (%1 deg, unwrapped %2 deg) is below required minimum %3 deg for official publish")
                                    .arg(angCov.effectiveSpanDeg, 0, 'f', 2)
                                    .arg(angCov.unwrappedSpanDeg, 0, 'f', 2)
                                    .arg(minRequiredDeg, 0, 'f', 2);
            cov.warnings.push_back(msg);
            return finishFail(msg);
        }

        // 3) Consistency with plannedAngularSpanDeg (honors open & closed endpoints + jitter, rejects under/over-rotation)
        if (plannedSpanAbs > 1e-3) {
            const double spanTolDeg = std::min(
                0.05 * plannedSpanAbs,
                std::max({2.5 * nominalStepDeg, 5.0, 2.0 * std::max(0.0, evalHeader.validationPolicy.angleDeviationToleranceDeg)}));
            const double effErr = std::abs(angCov.effectiveSpanDeg - plannedSpanAbs);
            const double unwrapErr = std::abs(angCov.unwrappedSpanDeg - plannedSpanAbs);
            if (std::min(effErr, unwrapErr) > spanTolDeg) {
                const QString msg = QStringLiteral(
                    "Measured angular span (%1 deg effective, %2 deg unwrapped) mismatches plannedAngularSpanDeg (%3 deg, tolerance %4 deg)")
                                        .arg(angCov.effectiveSpanDeg, 0, 'f', 2)
                                        .arg(angCov.unwrappedSpanDeg, 0, 'f', 2)
                                        .arg(plannedSpanAbs, 0, 'f', 2)
                                        .arg(spanTolDeg, 0, 'f', 2);
                cov.warnings.push_back(msg);
                return finishFail(msg);
            }
        }
    }
    cov.axialRayReachMinMm = zReachMin;
    cov.axialRayReachMaxMm = zReachMax;
    const double effVoxZ = (std::isfinite(effectiveVoxelHeightMm) && effectiveVoxelHeightMm > 1e-9)
                               ? effectiveVoxelHeightMm
                               : evalHeader.toBaseReconGeometry().voxelHeightMm;
    const int nzSlices = currentRoi.nz(effVoxZ);
    cov.requestedSliceCount = nzSlices;
    cov.coveredSliceCount = 0;
    cov.uncoveredBottomSliceCount = 0;
    cov.uncoveredTopSliceCount = 0;
    for (int k = 0; k < nzSlices; ++k) {
        const double zCenter = currentRoi.zMinMm + (static_cast<double>(k) + 0.5) * effVoxZ;
        if (zCenter < zReachMin - 1e-6) ++cov.uncoveredBottomSliceCount;
        else if (zCenter > zReachMax + 1e-6) ++cov.uncoveredTopSliceCount;
        else ++cov.coveredSliceCount;
    }
    cov.uncoveredSliceCount = cov.uncoveredBottomSliceCount + cov.uncoveredTopSliceCount;

    if (currentRoi.zMaxMm <= zReachMin || currentRoi.zMinMm >= zReachMax || cov.coveredSliceCount <= 0) {
        QString msg = QStringLiteral("Requested reconstruction ROI Z [%1,%2] mm does not intersect imaged axial range [%3,%4] mm")
                          .arg(currentRoi.zMinMm, 0, 'f', 2).arg(currentRoi.zMaxMm, 0, 'f', 2)
                          .arg(zReachMin, 0, 'f', 2).arg(zReachMax, 0, 'f', 2);
        if (cov.hasMeasuredHelicalZ) {
            msg += QStringLiteral(" (planned Z [%1,%2] mm, measured Z [%3,%4] mm)")
                       .arg(cov.plannedHelicalZMinMm, 0, 'f', 2).arg(cov.plannedHelicalZMaxMm, 0, 'f', 2)
                       .arg(cov.measuredHelicalZMinMm, 0, 'f', 2).arg(cov.measuredHelicalZMaxMm, 0, 'f', 2);
        }
        cov.warnings.push_back(msg);
        return finishFail(msg);
    }
    if (cov.uncoveredSliceCount > 0) {
        QStringList ranges;
        if (cov.uncoveredBottomSliceCount > 0) {
            ranges << QStringLiteral("1..%1").arg(cov.uncoveredBottomSliceCount);
        }
        if (cov.uncoveredTopSliceCount > 0) {
            ranges << QStringLiteral("%1..%2").arg(nzSlices - cov.uncoveredTopSliceCount + 1).arg(nzSlices);
        }
        const QString msg = QStringLiteral(
            "Axial zero-ray coverage: %1/%2 requested slice(s) (1-based slices %3) lie completely outside "
            "geometrically ray-reachable Z [%4,%5] mm (cone-complete Z [%6,%7] mm); adjust ROI Z or explicitly confirm zero-ray slices")
                                .arg(cov.uncoveredSliceCount).arg(nzSlices).arg(ranges.join(QStringLiteral(", ")))
                                .arg(zReachMin, 0, 'f', 2).arg(zReachMax, 0, 'f', 2)
                                .arg(cov.zValidMinMm, 0, 'f', 2).arg(cov.zValidMaxMm, 0, 'f', 2);
        cov.warnings.push_back(msg);
        if (!allowZeroRayUncoveredSlices) {
            return finishFail(msg);
        }
    }
    if (currentRoi.zMinMm < cov.zValidMinMm || currentRoi.zMaxMm > cov.zValidMaxMm) {
        cov.partialConeEdgeCoverage = true;
        cov.warnings.push_back(QStringLiteral("Requested ROI Z [%1,%2] mm extends partially beyond cone-complete Z [%3,%4] mm")
                                   .arg(currentRoi.zMinMm, 0, 'f', 2).arg(currentRoi.zMaxMm, 0, 'f', 2)
                                   .arg(cov.zValidMinMm, 0, 'f', 2).arg(cov.zValidMaxMm, 0, 'f', 2));
    }

    if (outCoverage) *outCoverage = cov;
    return true;
}

} // namespace ct::recon
