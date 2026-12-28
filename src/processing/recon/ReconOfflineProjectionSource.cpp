#include "processing/recon/ReconProjectionSource.h"

#include "processing/helical/HelicalDatasetIO.h"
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

OfflineDatasetProjectionSource::OfflineDatasetProjectionSource(bool forceRawBinary)
    : forceRawBinary_(forceRawBinary) {}

bool OfflineDatasetProjectionSource::open(const QString &runDir, QString *error) {
    v1Delegate_.reset();
    legacyInfo_ = {};
    legacyHeader_ = {};
    legacyWatermark_ = {};
    legacyRecords_.clear();

    if (CommittedStreamProjectionSource::isSessionV1Directory(runDir)) {
        auto del = std::make_unique<CommittedStreamProjectionSource>();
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
                                     const IProjectionSource *source) {
    ReconSessionHeader evalHeader = baseHeader;
    if (std::isfinite(lockedUCorPx)) {
        evalHeader.detector.corResidualPx = lockedUCorPx - evalHeader.detector.principalPointOutputX;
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
            const double plannedSpan = zPlanMax - zPlanMin;
            const double pitchAbs = std::abs(evalHeader.helical.plannedPitchMmPerTurn);
            const double plannedDirSign = (evalHeader.helical.helicalDir == HelicalDirection::Upward) ? 1.0 : -1.0;
            const double dzPerFrame = pitchAbs / static_cast<double>(std::max(1, evalHeader.projsPerTurn));
            const double syncTol = std::max(0.0, evalHeader.validationPolicy.szDzSyncToleranceMm);
            const double baseJitterFloor = (pitchAbs > 1e-6) ? std::min(0.5, 0.25 * pitchAbs) : 0.05;
            const double stallBandMm = (pitchAbs > 1e-6)
                                           ? std::min(0.20 * pitchAbs, std::max({0.05, 2.5 * syncTol, 0.5 * dzPerFrame}))
                                           : std::max(0.05, 2.5 * syncTol);

            double measZMin = std::numeric_limits<double>::infinity();
            double measZMax = -std::numeric_limits<double>::infinity();
            double measZFirst = 0.0, measZLast = 0.0;
            double prevZ = 0.0, prevAngle = 0.0;
            int roiIntersectingFrames = 0;

            int worstJumpIdx = -1;
            double worstJumpMm = 0.0, worstJumpExpectedMm = 0.0;
            int stallAnchorIdx = 1;
            double stallAnchorAngle = 0.0, stallMinZ = 0.0, stallMaxZ = 0.0;
            int worstStallStartIdx = -1, worstStallEndIdx = -1;
            double worstStallExpectedMm = 0.0, worstStallActualSpanMm = 0.0;

            std::vector<double> measZs;
            measZs.reserve(static_cast<std::size_t>(evalHeader.plannedProjectionCount));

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
                if (zObj + zConeMax > currentRoi.zMinMm && zObj + zConeMin < currentRoi.zMaxMm) {
                    ++roiIntersectingFrames;
                }
                if (measZs.empty()) {
                    measZFirst = zObj;
                    stallAnchorIdx = idx;
                    stallAnchorAngle = rec.cumulativeAngleDeg;
                    stallMinZ = zObj;
                    stallMaxZ = zObj;
                } else if (plannedSpan > 1e-3) {
                    const double stepAbs = std::abs(zObj - prevZ);
                    const double dAngle = (std::isfinite(rec.cumulativeAngleDeg) && std::isfinite(prevAngle))
                                              ? std::abs(rec.cumulativeAngleDeg - prevAngle)
                                              : 0.0;
                    const double expectedStep = (dAngle > 1e-6 && pitchAbs > 1e-6)
                                                    ? (pitchAbs * dAngle / 360.0)
                                                    : dzPerFrame;
                    const double maxAllowedStep = std::max({baseJitterFloor, 4.0 * syncTol, 4.0 * expectedStep, 0.05 * pitchAbs});
                    if (stepAbs > maxAllowedStep && stepAbs > worstJumpMm) {
                        worstJumpIdx = idx;
                        worstJumpMm = stepAbs;
                        worstJumpExpectedMm = expectedStep;
                    }
                    const double nextMinZ = std::min(stallMinZ, zObj);
                    const double nextMaxZ = std::max(stallMaxZ, zObj);
                    if (nextMaxZ - nextMinZ <= stallBandMm) {
                        stallMinZ = nextMinZ;
                        stallMaxZ = nextMaxZ;
                        const double expAngleTravel = (std::isfinite(rec.cumulativeAngleDeg) && std::isfinite(stallAnchorAngle) && pitchAbs > 1e-6)
                                                          ? (pitchAbs * std::abs(rec.cumulativeAngleDeg - stallAnchorAngle) / 360.0)
                                                          : 0.0;
                        const double expFrameTravel = dzPerFrame * static_cast<double>(idx - stallAnchorIdx);
                        const double expTravel = std::max(expAngleTravel, expFrameTravel);
                        if (expTravel > worstStallExpectedMm) {
                            worstStallStartIdx = stallAnchorIdx;
                            worstStallEndIdx = idx;
                            worstStallExpectedMm = expTravel;
                            worstStallActualSpanMm = stallMaxZ - stallMinZ;
                        }
                    } else {
                        stallAnchorIdx = idx;
                        stallAnchorAngle = rec.cumulativeAngleDeg;
                        stallMinZ = zObj;
                        stallMaxZ = zObj;
                    }
                }
                prevZ = zObj;
                prevAngle = rec.cumulativeAngleDeg;
                measZLast = zObj;
                measZMin = std::min(measZMin, zObj);
                measZMax = std::max(measZMax, zObj);
                measZs.push_back(zObj);
            }
            if (!measZs.empty()) {
                cov.hasMeasuredHelicalZ = true;
                cov.measuredHelicalZMinMm = measZMin;
                cov.measuredHelicalZMaxMm = measZMax;
                activeZMin = measZMin;
                activeZMax = measZMax;

                cov.zValidMinMm = measZMin + cov.helicalLeadInMarginMm;
                cov.zValidMaxMm = measZMax - cov.helicalLeadInMarginMm;
                if (cov.zValidMinMm > cov.zValidMaxMm) {
                    const double mid = 0.5 * (measZMin + measZMax);
                    cov.zValidMinMm = mid;
                    cov.zValidMaxMm = mid;
                }

                const double measNetDelta = measZLast - measZFirst;
                const double measDirectedTravel = measNetDelta * plannedDirSign;
                const double measSpan = measZMax - measZMin;

                if (evalHeader.plannedProjectionCount >= 2 && plannedSpan > 1e-3) {
                    const double jitterTolMm = std::min(
                        0.25 * plannedSpan,
                        std::max({0.05, 2.0 * syncTol, 0.5 * dzPerFrame}));
                    const double minTravelMm = std::max(jitterTolMm, 0.15 * plannedSpan);
                    if (measDirectedTravel < -jitterTolMm) {
                        const QString msg = QStringLiteral(
                            "Measured helical Z trajectory is reversed relative to planned direction "
                            "(planned Z [%1, %2] mm, measured Z [%3, %4] mm, net delta %5 mm)")
                                                .arg(zPlanMin, 0, 'f', 2).arg(zPlanMax, 0, 'f', 2)
                                                .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2)
                                                .arg(measNetDelta, 0, 'f', 2);
                        cov.warnings.push_back(msg);
                        return finishFail(msg);
                    }
                    if (measSpan < minTravelMm || measDirectedTravel < minTravelMm) {
                        const QString msg = QStringLiteral(
                            "Measured helical Z travel stalled or severely insufficient "
                            "(planned Z [%1, %2] mm [span %3 mm], measured Z [%4, %5] mm [span %6 mm, directed %7 mm])")
                                                .arg(zPlanMin, 0, 'f', 2).arg(zPlanMax, 0, 'f', 2)
                                                .arg(plannedSpan, 0, 'f', 2)
                                                .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2)
                                                .arg(measSpan, 0, 'f', 2).arg(measDirectedTravel, 0, 'f', 2);
                        cov.warnings.push_back(msg);
                        return finishFail(msg);
                    }

                    QStringList issues;
                    if (roiIntersectingFrames == 0) {
                        issues.push_back(QStringLiteral("requested ROI Z [%1, %2] mm does not intersect any measured projection ray cone (0/%3 frames)")
                                             .arg(currentRoi.zMinMm, 0, 'f', 2).arg(currentRoi.zMaxMm, 0, 'f', 2)
                                             .arg(static_cast<int>(measZs.size())));
                    }
                    if (worstJumpIdx > 0) {
                        issues.push_back(QStringLiteral("abnormal Z jump of %1 mm at frame #%2->#%3 (expected %4 mm)")
                                             .arg(worstJumpMm, 0, 'f', 2).arg(worstJumpIdx - 1).arg(worstJumpIdx)
                                             .arg(worstJumpExpectedMm, 0, 'f', 2));
                    }
                    const double maxAllowedStallExpectedMm = std::max({3.0 * stallBandMm, 0.10 * pitchAbs, 3.0 * dzPerFrame});
                    if (worstStallStartIdx > 0 && worstStallExpectedMm > maxAllowedStallExpectedMm) {
                        issues.push_back(QStringLiteral("prolonged Z stall across frames #%1..#%2 (span %3 mm vs expected %4 mm)")
                                             .arg(worstStallStartIdx).arg(worstStallEndIdx)
                                             .arg(worstStallActualSpanMm, 0, 'f', 2).arg(worstStallExpectedMm, 0, 'f', 2));
                    }
                    std::sort(measZs.begin(), measZs.end());
                    double maxGap = 0.0, gapLo = 0.0, gapHi = 0.0;
                    for (std::size_t i = 1; i < measZs.size(); ++i) {
                        const double g = measZs[i] - measZs[i - 1];
                        if (g > maxGap) { maxGap = g; gapLo = measZs[i - 1]; gapHi = measZs[i]; }
                    }
                    const double maxAllowedGapMm = std::max({baseJitterFloor, 4.0 * syncTol, 4.0 * dzPerFrame, 0.10 * pitchAbs});
                    if (maxGap > maxAllowedGapMm) {
                        issues.push_back(QStringLiteral("large unmeasured Z gap of %1 mm between [%2, %3] mm")
                                             .arg(maxGap, 0, 'f', 2).arg(gapLo, 0, 'f', 2).arg(gapHi, 0, 'f', 2));
                    }
                    if (!issues.isEmpty()) {
                        const QString msg = QStringLiteral("Measured helical Z trajectory discontinuity: %1 (planned Z [%2, %3] mm, measured Z [%4, %5] mm)")
                                                .arg(issues.join(QStringLiteral("; ")))
                                                .arg(zPlanMin, 0, 'f', 2).arg(zPlanMax, 0, 'f', 2)
                                                .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2);
                        cov.warnings.push_back(msg);
                        return finishFail(msg);
                    }
                } else if (roiIntersectingFrames == 0) {
                    const QString msg = QStringLiteral("Requested ROI Z [%1, %2] mm does not intersect any measured projection ray cone (planned Z [%3, %4] mm, measured Z [%5, %6] mm)")
                                            .arg(currentRoi.zMinMm, 0, 'f', 2).arg(currentRoi.zMaxMm, 0, 'f', 2)
                                            .arg(zPlanMin, 0, 'f', 2).arg(zPlanMax, 0, 'f', 2)
                                            .arg(measZMin, 0, 'f', 2).arg(measZMax, 0, 'f', 2);
                    cov.warnings.push_back(msg);
                    return finishFail(msg);
                }
            }
        }
        zReachMin += activeZMin;
        zReachMax += activeZMax;
    }
    if (currentRoi.zMaxMm <= zReachMin || currentRoi.zMinMm >= zReachMax) {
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
    if (currentRoi.zMinMm < cov.zValidMinMm || currentRoi.zMaxMm > cov.zValidMaxMm) {
        cov.warnings.push_back(QStringLiteral("Requested ROI Z [%1,%2] mm extends partially beyond cone-complete Z [%3,%4] mm")
                                   .arg(currentRoi.zMinMm, 0, 'f', 2).arg(currentRoi.zMaxMm, 0, 'f', 2)
                                   .arg(cov.zValidMinMm, 0, 'f', 2).arg(cov.zValidMaxMm, 0, 'f', 2));
    }

    if (outCoverage) *outCoverage = cov;
    return true;
}

} // namespace ct::recon
