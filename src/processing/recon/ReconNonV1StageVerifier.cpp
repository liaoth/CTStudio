#include "processing/recon/ReconNonV1PublishInternal.h"

#include "processing/helical/HelicalDatasetIO.h"

#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QStorageInfo>

#include <algorithm>
#include <set>

namespace ct::recon::detail {
namespace {

bool parseMetadataJsonObject(const QString &metaPath, QJsonObject *outObj, QString *outError) {
    QFile f(metaPath);
    if (!f.open(QIODevice::ReadOnly)) {
        if (outError) *outError = QStringLiteral("Failed to read metadata file: %1").arg(metaPath);
        return false;
    }
    QJsonParseError pe{};
    const QJsonDocument doc = QJsonDocument::fromJson(f.readAll(), &pe);
    if (pe.error != QJsonParseError::NoError || !doc.isObject()) {
        if (outError) *outError = QStringLiteral("Malformed metadata JSON: %1").arg(metaPath);
        return false;
    }
    if (outObj) *outObj = doc.object();
    return true;
}

} // namespace

bool captureStartupTargetSnapshot(const QString &officialOutDir,
                                  const QString &filePrefix,
                                  int expectedNx,
                                  int expectedNy,
                                  int expectedNz,
                                  OutputBitDepth expectedBitDepth,
                                  bool skipExistingSlabs,
                                  const std::atomic<bool> *cancelFlag,
                                  ResumeTargetSnapshot *outSnapshot,
                                  bool *outCanceled,
                                  QString *outError) {
    if (outCanceled) *outCanceled = false;
    if (!outSnapshot) return false;
    *outSnapshot = {};

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    if (!checkPathIsRegularOrAbsent(officialMetaPath, &outSnapshot->hadPriorMeta, outError)) {
        return false;
    }
    for (int k = 0; k < expectedNz; ++k) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(sliceTiffPath(officialOutDir, filePrefix, k), &existsReg, outError)) {
            return false;
        }
    }

    if (outSnapshot->hadPriorMeta) {
        outSnapshot->hasPriorMetaRecord =
            helical::computeSliceFileRecord(officialMetaPath, &outSnapshot->priorMetaRecord, nullptr);
        outSnapshot->priorLedgerValid = readLedgerFromFile(officialMetaPath, &outSnapshot->priorLedger);
    }

    if (skipExistingSlabs && !checkNoUnauthorizedTailSlices(officialOutDir, filePrefix, expectedNz, outError)) {
        return false;
    }

    const bool hasPriorOwned = hasPriorOwnedArtifacts(officialOutDir, filePrefix);
    outSnapshot->active = skipExistingSlabs && hasPriorOwned;
    if (!outSnapshot->active) {
        return true;
    }

    if (!outSnapshot->hadPriorMeta || !outSnapshot->hasPriorMetaRecord) {
        if (outError) {
            *outError = QStringLiteral("Resume rejected: existing slices found without readable recon_metadata.json in %1")
                            .arg(officialOutDir);
        }
        return false;
    }

    if (!outSnapshot->priorLedgerValid) {
        return true;
    }

    for (int k = 0; k < expectedNz; ++k) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        const QString dst = sliceTiffPath(officialOutDir, filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) {
            return false;
        }
        const auto origIt = outSnapshot->priorLedger.committedSlices.find(k);
        if (origIt == outSnapshot->priorLedger.committedSlices.end()) {
            if (existsReg) {
                if (outError) {
                    *outError = QStringLiteral(
                                    "Resume conflict: uncommitted file already exists at target slice (%1); "
                                    "refusing to overwrite")
                                    .arg(dst);
                }
                return false;
            }
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::UncommittedAtStart, false, {}, {}};
            continue;
        }

        if (!existsReg) {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::MissingAtStart, false, {}, {}};
            continue;
        }

        if (QFileInfo(dst).size() == 0) {
            EmptyFileIdentity emptyId;
            if (!captureEmptyFileIdentity(dst, &emptyId, outError)) {
                return false;
            }
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::EmptyCorruptAtStart, false, {}, emptyId};
            continue;
        }

        helical::CommittedSliceRecord diskRec;
        if (!helical::computeSliceFileRecord(dst, &diskRec, outError)) {
            return false;
        }
        const bool intact =
            recordsEqual(diskRec, origIt->second) &&
            helical::validateExistingSliceTiff(dst, expectedNx, expectedNy, expectedBitDepth);
        if (intact) {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::IntactAtStart, true, origIt->second, {}};
        } else {
            outSnapshot->slices[k] = ResumeSliceSnapshot{ResumeTargetState::CorruptAtStart, true, diskRec, {}};
        }
    }
    return true;
}

bool stagePriorResumeFiles(const QString &officialOutDir,
                           const QString &stageDir,
                           const QString &filePrefix,
                           int expectedNz,
                           const ResumeTargetSnapshot &snapshot,
                           const std::atomic<bool> *cancelFlag,
                           bool *outCanceled,
                           QString *outError) {
    if (outCanceled) *outCanceled = false;
    if (!snapshot.active) return true;

    if (cancelFlag && cancelFlag->load()) {
        if (outCanceled) *outCanceled = true;
        if (outError) *outError = QStringLiteral("Canceled");
        return false;
    }

    qint64 requiredBytes = std::max<qint64>(0, snapshot.priorMetaRecord.byteSize);
    std::vector<int> intactToStage;
    if (snapshot.priorLedgerValid) {
        intactToStage.reserve(snapshot.slices.size());
        for (const auto &[k, snap] : snapshot.slices) {
            if (k < 0 || k >= expectedNz) continue;
            if (snap.state == ResumeTargetState::IntactAtStart && snap.hasExpectedRecord) {
                intactToStage.push_back(k);
                requiredBytes += std::max<qint64>(0, snap.expectedRecord.byteSize);
            }
        }
    }

    const QStorageInfo storage(officialOutDir);
    if (storage.isValid() && storage.bytesAvailable() >= 0 && storage.bytesAvailable() < requiredBytes) {
        if (outError) {
            *outError = QStringLiteral(
                            "Insufficient free disk space to stage %1 bytes of prior committed slices for resume "
                            "(available: %2 bytes in %3)")
                            .arg(requiredBytes)
                            .arg(storage.bytesAvailable())
                            .arg(officialOutDir);
        }
        return false;
    }

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    if (!QFile::copy(officialMetaPath, QDir(stageDir).filePath(QStringLiteral("recon_metadata.json")))) {
        if (outError) *outError = QStringLiteral("Failed to stage prior recon_metadata.json for resume");
        return false;
    }

    for (const int k : intactToStage) {
        if (cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        const QString srcSlice = sliceTiffPath(officialOutDir, filePrefix, k);
        if (!QFile::copy(srcSlice, sliceTiffPath(stageDir, filePrefix, k))) {
            if (outError) *outError = QStringLiteral("Failed to stage committed slice %1 for resume").arg(srcSlice);
            return false;
        }
    }
    return true;
}

bool validateStagedOutputsBeforePublish(const QString &stageDir,
                                        const QString &filePrefix,
                                        bool resOk,
                                        int expectedNx,
                                        int expectedNy,
                                        int expectedNz,
                                        OutputBitDepth expectedBitDepth,
                                        const std::atomic<bool> *cancelFlag,
                                        helical::OfflineSlabLedger *outStagedLedger,
                                        std::vector<int> *outRequiredIndices,
                                        bool *outCanceled,
                                        QString *outError,
                                        StagedMetadataAnchor *outMetaAnchor,
                                        const helical::ReconBatchExecutionProof *backendProof) {
    if (outCanceled) *outCanceled = false;
    if (outStagedLedger) *outStagedLedger = {};
    if (outRequiredIndices) outRequiredIndices->clear();
    if (outMetaAnchor) *outMetaAnchor = {};

    const QString stageMeta = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));
    bool metaExists = false;
    if (!checkPathIsRegularOrAbsent(stageMeta, &metaExists, outError)) return false;
    if (!metaExists) {
        if (outError) *outError = QStringLiteral("Expected staged recon_metadata.json ledger is missing before publish");
        return false;
    }
    QJsonObject metaObj;
    if (!parseMetadataJsonObject(stageMeta, &metaObj, outError) ||
        !helical::parseOfflineSlabLedgerFromJson(metaObj, outStagedLedger, outError)) {
        return false;
    }
    const int expectedBits = (expectedBitDepth == OutputBitDepth::UInt16) ? 16 : 32;
    if (metaObj.value(QStringLiteral("sliceWidth")).toInt(-1) != expectedNx ||
        metaObj.value(QStringLiteral("sliceHeight")).toInt(-1) != expectedNy ||
        metaObj.value(QStringLiteral("totalSlices")).toInt(-1) != expectedNz ||
        metaObj.value(QStringLiteral("bitDepth")).toInt(-1) != expectedBits) {
        if (outError) {
            *outError = QStringLiteral(
                            "Staged recon_metadata.json dimensions/bitDepth do not match expected %1×%2×%3 (%4-bit)")
                            .arg(expectedNx).arg(expectedNy).arg(expectedNz).arg(expectedBits);
        }
        return false;
    }

    const QString metaSrcDir = metaObj.contains(QStringLiteral("sourceDirectory"))
                                   ? QDir::cleanPath(metaObj.value(QStringLiteral("sourceDirectory")).toString())
                                   : (metaObj.contains(QStringLiteral("inputDir"))
                                          ? QDir::cleanPath(metaObj.value(QStringLiteral("inputDir")).toString())
                                          : QString());
    const QString metaJobSig = metaObj.value(QStringLiteral("jobSignature")).toString().trimmed().toLower();
    const QString metaProjDig =
        metaObj.value(QStringLiteral("projectionContentDigest")).toString().trimmed().toLower();

    // Cross-check staged JSON against the backend's authoritative in-memory executionProof so
    // replacing stageDir files (even an entire valid foreign volume + JSON) during progress callbacks
    // can NEVER hijack the validation baseline!
    if (backendProof != nullptr) {
        if (!backendProof->valid) {
            if (outError) *outError = QStringLiteral("Backend did not produce a valid in-memory execution proof");
            return false;
        }
        if (backendProof->sliceWidth != expectedNx || backendProof->sliceHeight != expectedNy ||
            backendProof->totalSlices != expectedNz || backendProof->bitDepth != expectedBits) {
            if (outError) *outError = QStringLiteral("Backend execution proof dimensions/bitDepth mismatch");
            return false;
        }
        if (!backendProof->sourceDirectory.isEmpty() && !metaSrcDir.isEmpty() &&
            metaSrcDir != QDir::cleanPath(backendProof->sourceDirectory)) {
            if (outError) {
                *outError = QStringLiteral("Staged metadata sourceDirectory (%1) does not match executed job (%2)")
                                .arg(metaSrcDir, backendProof->sourceDirectory);
            }
            return false;
        }
        if (!backendProof->jobSignature.isEmpty() && metaJobSig != backendProof->jobSignature) {
            if (outError) {
                *outError = QStringLiteral("Staged metadata jobSignature does not match in-memory executed job");
            }
            return false;
        }
        if (!backendProof->projectionContentDigest.isEmpty() && metaProjDig != backendProof->projectionContentDigest) {
            if (outError) {
                *outError = QStringLiteral("Staged metadata projectionContentDigest does not match executed job");
            }
            return false;
        }
        if (outStagedLedger->runGeneration != backendProof->runGeneration ||
            outStagedLedger->autoWindowVerificationVersion != backendProof->autoWindowVerificationVersion) {
            if (outError) {
                *outError = QStringLiteral("Staged metadata runGeneration does not match in-memory executed job");
            }
            return false;
        }
        if (outStagedLedger->committedSlices.size() != backendProof->committedSlices.size()) {
            if (outError) {
                *outError = QStringLiteral("Staged ledger committed slice count (%1) differs from executed job (%2)")
                                .arg(outStagedLedger->committedSlices.size())
                                .arg(backendProof->committedSlices.size());
            }
            return false;
        }
        for (const auto &[k, pRec] : backendProof->committedSlices) {
            const auto it = outStagedLedger->committedSlices.find(k);
            if (it == outStagedLedger->committedSlices.end() ||
                it->second.byteSize != pRec.byteSize ||
                it->second.sha256.compare(pRec.sha256, Qt::CaseInsensitive) != 0) {
                if (outError) {
                    *outError = QStringLiteral(
                                    "Staged ledger slice record #%1 does not match in-memory backend proof")
                                    .arg(k);
                }
                return false;
            }
        }
    }

    if (outMetaAnchor) {
        helical::CommittedSliceRecord metaRec;
        if (!helical::computeSliceFileRecord(stageMeta, &metaRec, outError)) return false;
        outMetaAnchor->valid = true;
        outMetaAnchor->initialMetaRecord = std::move(metaRec);
        outMetaAnchor->sourceDirectory =
            (backendProof && backendProof->valid && !backendProof->sourceDirectory.isEmpty())
                ? QDir::cleanPath(backendProof->sourceDirectory)
                : metaSrcDir;
        outMetaAnchor->jobSignature =
            (backendProof && backendProof->valid && !backendProof->jobSignature.isEmpty())
                ? backendProof->jobSignature
                : metaJobSig;
        outMetaAnchor->projectionContentDigest =
            (backendProof && backendProof->valid && !backendProof->projectionContentDigest.isEmpty())
                ? backendProof->projectionContentDigest
                : metaProjDig;
    }

    std::vector<int> required;
    if (resOk) {
        required.reserve(static_cast<std::size_t>(std::max(0, expectedNz)));
        for (int k = 0; k < expectedNz; ++k) {
            if (outStagedLedger->committedSlices.find(k) == outStagedLedger->committedSlices.end()) {
                if (outError) {
                    *outError = QStringLiteral("Staged ledger is incomplete: missing committed slice %1/%2")
                                    .arg(k).arg(expectedNz);
                }
                return false;
            }
            required.push_back(k);
        }
    } else {
        for (const auto &[k, rec] : outStagedLedger->committedSlices) {
            if (k < 0 || k >= expectedNz) {
                if (outError) *outError = QStringLiteral("Staged ledger contains out-of-range slice index %1").arg(k);
                return false;
            }
            required.push_back(k);
        }
    }

    for (const int k : required) {
        if (resOk && cancelFlag && cancelFlag->load()) {
            if (outCanceled) *outCanceled = true;
            if (outError) *outError = QStringLiteral("Canceled");
            return false;
        }
        const QString src = sliceTiffPath(stageDir, filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(src, &existsReg, outError)) return false;
        if (!existsReg) {
            if (outError) *outError = QStringLiteral("Staged slice missing before publish: %1").arg(src);
            return false;
        }
        if (!helical::validateExistingSliceTiff(src, expectedNx, expectedNy, expectedBitDepth)) {
            if (outError) {
                *outError = QStringLiteral("Staged slice failed dimension/bit-depth/strip validation (%1×%2): %3")
                                .arg(expectedNx).arg(expectedNy).arg(src);
            }
            return false;
        }
        const auto it = outStagedLedger->committedSlices.find(k);
        if (it == outStagedLedger->committedSlices.end() || !helical::verifyFileMatchesRecord(src, it->second)) {
            if (outError) {
                *outError = QStringLiteral("Staged slice content does not match committed ledger SHA-256: %1").arg(src);
            }
            return false;
        }
    }

    if (outRequiredIndices) *outRequiredIndices = std::move(required);
    return true;
}

bool buildPublishPlanBeforeCommit(const QString &officialOutDir,
                                  const QString &stageDir,
                                  const QString &filePrefix,
                                  int expectedNz,
                                  bool skipExistingSlabs,
                                  bool publishMetadata,
                                  const ResumeTargetSnapshot &snapshot,
                                  const helical::OfflineSlabLedger &stagedLedger,
                                  const std::vector<int> &requiredIndices,
                                  std::vector<CommitEntry> *outCommitList,
                                  std::vector<EvictEntry> *outStaleEvictions,
                                  QString *outError,
                                  const helical::ReconBatchExecutionProof *backendProof) {
    if (!outCommitList || !outStaleEvictions) return false;
    outCommitList->clear();
    outStaleEvictions->clear();

    const QString officialMetaPath = QDir(officialOutDir).filePath(QStringLiteral("recon_metadata.json"));
    const QString stageMetaPath = QDir(stageDir).filePath(QStringLiteral("recon_metadata.json"));

    if (!skipExistingSlabs) {
        if (!collectStaleTailEvictionsForOverwrite(officialOutDir, filePrefix, expectedNz,
                                                   snapshot.priorLedgerValid, snapshot.priorLedger,
                                                   outStaleEvictions, outError)) {
            return false;
        }
    } else if (!checkNoUnauthorizedTailSlices(officialOutDir, filePrefix, expectedNz, outError)) {
        return false;
    }

    if (snapshot.active && snapshot.priorLedgerValid) {
        for (const auto &[k, snap] : snapshot.slices) {
            const QString dst = sliceTiffPath(officialOutDir, filePrefix, k);
            if (snap.state == ResumeTargetState::IntactAtStart ||
                snap.state == ResumeTargetState::CorruptAtStart) {
                bool existsReg = false;
                if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) return false;
                if (!existsReg || !snap.hasExpectedRecord ||
                    !helical::verifyFileMatchesRecord(dst, snap.expectedRecord)) {
                    if (outError) {
                        *outError = QStringLiteral(
                                        "Resume conflict: target slice (%1) changed externally during reconstruction; "
                                        "aborting publish to preserve external file")
                                        .arg(dst);
                    }
                    return false;
                }
            } else if (snap.state == ResumeTargetState::EmptyCorruptAtStart) {
                QString idErr;
                if (!verifyEmptyFileMatchesIdentity(dst, snap.emptyIdentity, &idErr)) {
                    if (outError) {
                        *outError = QStringLiteral(
                                        "Resume conflict: previously empty slice (%1) changed externally during "
                                        "reconstruction; aborting publish to preserve external file (%2)")
                                        .arg(dst, idErr);
                    }
                    return false;
                }
            }
        }
    }

    const bool hasProof = (backendProof != nullptr && backendProof->valid);
    std::set<int> recomputedSet;
    if (hasProof) {
        recomputedSet.insert(backendProof->recomputedSliceIndices.begin(),
                             backendProof->recomputedSliceIndices.end());
    }
    if (snapshot.active && snapshot.priorLedgerValid && hasProof && recomputedSet.empty() &&
        stagedLedger.runGeneration != snapshot.priorLedger.runGeneration) {
        if (outError) {
            *outError = QStringLiteral(
                            "Resume conflict: full-skip run reported a different runGeneration than prior ledger; "
                            "refusing to publish");
        }
        return false;
    }

    outCommitList->reserve(requiredIndices.size() + 1u);
    for (const int k : requiredIndices) {
        const auto stagedIt = stagedLedger.committedSlices.find(k);
        if (stagedIt == stagedLedger.committedSlices.end()) {
            if (outError) *outError = QStringLiteral("Missing committed ledger record for slice %1").arg(k);
            return false;
        }
        const QString name = sliceTiffName(filePrefix, k);
        const QString src = QDir(stageDir).filePath(name);
        const QString dst = QDir(officialOutDir).filePath(name);

        CommitEntry entry;
        entry.src = src;
        entry.dst = dst;
        entry.name = name;
        entry.verifyCommittedRecord = true;
        entry.verifySliceTiffSpec = true;
        entry.expectedCommittedRecord = stagedIt->second;

        if (snapshot.active && snapshot.priorLedgerValid) {
            const auto snapIt = snapshot.slices.find(k);
            if (snapIt == snapshot.slices.end() ||
                snapIt->second.state == ResumeTargetState::UncommittedAtStart ||
                snapIt->second.state == ResumeTargetState::MissingAtStart) {
                entry.allowReplace = false;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            const ResumeSliceSnapshot &snap = snapIt->second;
            if (snap.state == ResumeTargetState::IntactAtStart) {
                if (recordsEqual(snap.expectedRecord, stagedIt->second)) {
                    continue; // Already verified intact & unchanged in officialOutDir.
                }
                // NEVER overwrite an intact slice unless the backend proved in memory that THIS run
                // actually recomputed it (e.g. same-slab neighbor repair)! Full-skip runs forbid any replacement.
                if (hasProof && recomputedSet.find(k) == recomputedSet.end()) {
                    if (outError) {
                        *outError = QStringLiteral(
                                        "Resume conflict: intact slice %1 differs from staged ledger despite not "
                                        "being recomputed by this run; refusing to overwrite")
                                        .arg(dst);
                    }
                    return false;
                }
                entry.allowReplace = true;
                entry.verifyBackupRecord = true;
                entry.requireExistsForBackup = true;
                entry.expectedBackupRecord = snap.expectedRecord;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            if (snap.state == ResumeTargetState::EmptyCorruptAtStart) {
                entry.allowReplace = true;
                entry.verifyBackupEmptyIdentity = true;
                entry.requireExistsForBackup = true;
                entry.expectedBackupEmptyIdentity = snap.emptyIdentity;
                outCommitList->push_back(std::move(entry));
                continue;
            }
            entry.allowReplace = true;
            entry.verifyBackupRecord = true;
            entry.requireExistsForBackup = true;
            entry.expectedBackupRecord = snap.expectedRecord;
            outCommitList->push_back(std::move(entry));
        } else {
            entry.allowReplace = !skipExistingSlabs;
            outCommitList->push_back(std::move(entry));
        }
    }

    if (publishMetadata) {
        CommitEntry metaEntry;
        metaEntry.src = stageMetaPath;
        metaEntry.dst = officialMetaPath;
        metaEntry.name = QStringLiteral("recon_metadata.json");
        metaEntry.allowReplace = snapshot.active || !skipExistingSlabs;
        metaEntry.verifyBackupRecord = snapshot.active && snapshot.hasPriorMetaRecord;
        metaEntry.requireExistsForBackup = snapshot.active && snapshot.hasPriorMetaRecord;
        metaEntry.expectedBackupRecord = snapshot.priorMetaRecord;
        outCommitList->push_back(std::move(metaEntry));
    } else if (!skipExistingSlabs && snapshot.hadPriorMeta) {
        outStaleEvictions->push_back(EvictEntry{
            officialMetaPath, QStringLiteral("recon_metadata.json"),
            /*verifyBackupRecord=*/snapshot.hasPriorMetaRecord,
            /*requireExistsForBackup=*/false,
            snapshot.priorMetaRecord});
    }
    return true;
}

bool verifyFinalPublishedDirectory(const QString &officialOutDir,
                                   const PublishFinalVerifySpec &spec,
                                   QString *outError) {
    if (!spec.enabled) return true;
    const QDir d(officialOutDir);
    if (!d.exists()) {
        if (outError) *outError = QStringLiteral("Official output directory vanished before final verification");
        return false;
    }

    // 1. Single canonical sequence audit: reject ANY non-canonical/duplicate filename or index outside allowedIndices.
    std::vector<SequenceFileEntry> seqEntries;
    enumeratePrefixSliceEntries(officialOutDir, spec.filePrefix, &seqEntries);
    std::set<int> seenCanonical;
    for (const auto &e : seqEntries) {
        if (!e.indexValid || !e.isCanonicalName) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: non-canonical slice filename (%1); "
                                "rolling back to preserve external file")
                                .arg(e.fullPath);
            }
            return false;
        }
        if (!seenCanonical.insert(e.index).second || spec.allowedIndices.find(e.index) == spec.allowedIndices.end()) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: unauthorized or duplicate slice (%1, index %2) "
                                "outside committed set; rolling back to preserve external file")
                                .arg(e.fullPath).arg(e.index);
            }
            return false;
        }
    }

    // 2. Single-pass integrity check across EVERY allowed slice (both newly moved-in and resume-skipped):
    //    regular file + TIFF dimensions/bit-depth/strips + exact committed ledger SHA-256.
    for (const int k : spec.allowedIndices) {
        const QString dst = sliceTiffPath(officialOutDir, spec.filePrefix, k);
        bool existsReg = false;
        if (!checkPathIsRegularOrAbsent(dst, &existsReg, outError)) return false;
        if (!existsReg) {
            if (outError) *outError = QStringLiteral("Final publish verification failed: missing slice %1").arg(dst);
            return false;
        }
        if (!helical::validateExistingSliceTiff(dst, spec.expectedNx, spec.expectedNy, spec.expectedBitDepth)) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: TIFF spec validation failed (%1×%2) for %3")
                                .arg(spec.expectedNx).arg(spec.expectedNy).arg(dst);
            }
            return false;
        }
        const auto it = spec.expectedLedger.committedSlices.find(k);
        if (it == spec.expectedLedger.committedSlices.end() || !helical::verifyFileMatchesRecord(dst, it->second)) {
            if (outError) {
                *outError = QStringLiteral(
                                "Final publish verification failed: published slice content does not match "
                                "committed SHA-256 for %1")
                                .arg(dst);
            }
            return false;
        }
    }
    return true;
}

} // namespace ct::recon::detail
