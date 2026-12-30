#pragma once

// Internal staging verifier and transactional publish contracts for non-v1 offline
// reconstruction guard. Strictly widget-free (Qt6::Core only).

#include "processing/helical/OfflineSlabLedger.h"
#include "processing/recon/ReconTypes.h"

#include <QDir>
#include <QString>

#include <atomic>
#include <cstdint>
#include <functional>
#include <map>
#include <set>
#include <vector>

namespace ct::recon::detail {

inline QString sliceTiffName(const QString &prefix, int index) {
    return QStringLiteral("%1%2.tiff").arg(prefix).arg(index, 5, 10, QLatin1Char('0'));
}

inline QString sliceTiffPath(const QString &dir, const QString &prefix, int index) {
    return QDir(dir).filePath(sliceTiffName(prefix, index));
}

// OS-level identity of a zero-byte regular file (preserved across same-volume rename into
// _prev_backup/, changed if replaced with non-empty data or recreated as a different file).
struct EmptyFileIdentity {
    bool valid = false;
    std::uint64_t volumeId = 0;
    std::uint64_t fileIdHigh = 0;
    std::uint64_t fileIdLow = 0;
    std::uint64_t creationTime = 0;
    std::uint64_t lastWriteTime = 0;

    bool operator==(const EmptyFileIdentity &o) const noexcept {
        return valid && o.valid &&
               volumeId == o.volumeId &&
               fileIdHigh == o.fileIdHigh &&
               fileIdLow == o.fileIdLow &&
               creationTime == o.creationTime &&
               lastWriteTime == o.lastWriteTime;
    }
};

// Target state captured at resume startup so publish can strictly distinguish pre-start
// damage (repairable if still unchanged) from mid-run external modifications (conflict!).
enum class ResumeTargetState {
    UncommittedAtStart = 0, // Absent and not committed in prior ledger -> NEVER overwrite
    MissingAtStart = 1,     // Committed in prior ledger but absent at start -> repair only if still absent
    IntactAtStart = 2,      // Committed in prior ledger and verified intact at start -> must remain unchanged
    CorruptAtStart = 3,     // Committed in prior ledger, non-empty corrupt at start -> repair only if exact bytes unchanged
    EmptyCorruptAtStart = 4 // Committed in prior ledger, truncated to 0 bytes at start -> repair only if still 0B & same identity
};

struct ResumeSliceSnapshot {
    ResumeTargetState state = ResumeTargetState::UncommittedAtStart;
    bool hasExpectedRecord = false;
    helical::CommittedSliceRecord expectedRecord;
    EmptyFileIdentity emptyIdentity;
};

struct ResumeTargetSnapshot {
    bool active = false;
    bool hadPriorMeta = false;
    bool priorLedgerValid = false;
    helical::OfflineSlabLedger priorLedger;
    bool hasPriorMetaRecord = false;
    helical::CommittedSliceRecord priorMetaRecord;
    std::map<int, ResumeSliceSnapshot> slices;
};

struct CommitEntry {
    QString src;
    QString dst;
    QString name;
    bool allowReplace = false;
    bool verifyBackupRecord = false;
    bool verifyBackupEmptyIdentity = false;
    bool requireExistsForBackup = false;
    helical::CommittedSliceRecord expectedBackupRecord;
    EmptyFileIdentity expectedBackupEmptyIdentity;
    // Incoming content verification (used when finalVerify.enabled == false; when finalVerify.enabled == true,
    // verifyFinalPublishedDirectory performs a single-pass check across all moved-in and skipped slices):
    bool verifyCommittedRecord = false;
    bool verifySliceTiffSpec = false;
    helical::CommittedSliceRecord expectedCommittedRecord;
};

struct EvictEntry {
    QString dst;
    QString name;
    bool verifyBackupRecord = false;
    bool requireExistsForBackup = false;
    helical::CommittedSliceRecord expectedBackupRecord;
};

// Immutable metadata anchor captured during validateStagedOutputsBeforePublish so swapping
// staged recon_metadata.json with another valid job's JSON before publish is rejected immediately.
struct StagedMetadataAnchor {
    bool valid = false;
    helical::CommittedSliceRecord initialMetaRecord;
    QString sourceDirectory;
    QString jobSignature;
    QString projectionContentDigest;
};

// Authoritative post-move final directory verification contract executed in Phase 3 BEFORE
// deleting stageDir/_prev_backup/. Validates moved-in + resume-skipped slices in a single pass,
// enforces canonical slice filenames (no duplicate/extra zero-padded variants), and pins published
// recon_metadata.json identity (runGeneration, jobSignature, dimensions, and exact slice records).
struct PublishFinalVerifySpec {
    bool enabled = false;
    QString filePrefix;
    int expectedNx = 0;
    int expectedNy = 0;
    int expectedNz = 0;
    OutputBitDepth expectedBitDepth = OutputBitDepth::UInt16;
    std::set<int> allowedIndices;
    helical::OfflineSlabLedger expectedLedger;
    StagedMetadataAnchor metaAnchor;
};

struct SequenceFileEntry {
    QString entryName;
    QString fullPath;
    int index = -1;
    bool indexValid = false;
    bool isCanonicalName = false;
};

// Verifies `path` is either absent or strictly a regular file (never directory/symlink/junction/device).
bool checkPathIsRegularOrAbsent(const QString &path, bool *outExistsAsRegular, QString *outError);

bool captureEmptyFileIdentity(const QString &path, EmptyFileIdentity *outId, QString *outError);
bool verifyEmptyFileMatchesIdentity(const QString &path, const EmptyFileIdentity &expectedId, QString *outError);

bool hasPriorOwnedArtifacts(const QString &outputDir, const QString &filePrefix);
bool readLedgerFromFile(const QString &metaPath, helical::OfflineSlabLedger *outLedger);
bool recordsEqual(const helical::CommittedSliceRecord &a, const helical::CommittedSliceRecord &b);

// Shared sequence enumerator for `<prefix><digits>.tiff`: flags any non-canonical zero-padding
// (e.g. slice_000001.tiff when canonical is slice_00001.tiff; allows valid >=100000 such as
// slice_100000.tiff) so fresh, resume, overwrite, and Phase 3 apply identical naming rules.
void enumeratePrefixSliceEntries(const QString &dirPath,
                                 const QString &filePrefix,
                                 std::vector<SequenceFileEntry> *outEntries);

// Rejects ANY non-canonical/duplicate same-prefix filename OR any canonical slice with index >= expectedNz.
bool checkNoUnauthorizedTailSlices(const QString &officialOutDir,
                                   const QString &filePrefix,
                                   int expectedNz,
                                   QString *outError);

// Collects ledger-owned canonical stale tail slices (index >= expectedNz) for overwrite mode.
// Rejects any non-canonical/duplicate filename (never evicting unregistered copies even if bytes match)
// and any extra tail not provably owned by `priorLedger`.
bool collectStaleTailEvictionsForOverwrite(const QString &officialOutDir,
                                           const QString &filePrefix,
                                           int expectedNz,
                                           bool priorLedgerValid,
                                           const helical::OfflineSlabLedger &priorLedger,
                                           std::vector<EvictEntry> *outEvictions,
                                           QString *outError);

// Captures officialOutDir's authoritative startup state (metadata record, ledger, and per-slice
// startup classification for [0, expectedNz)) before running the backend. Checks cancelFlag.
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
                                  QString *outError);

// Stages prior recon_metadata.json + ONLY IntactAtStart slices into stageDir for resume,
// checking available disk space up front and polling cancelFlag before each slice copy.
bool stagePriorResumeFiles(const QString &officialOutDir,
                           const QString &stageDir,
                           const QString &filePrefix,
                           int expectedNz,
                           const ResumeTargetSnapshot &snapshot,
                           const std::atomic<bool> *cancelFlag,
                           bool *outCanceled,
                           QString *outError);

// Validates staged outputs against the ALWAYS-ON staged recon_metadata.json ledger before
// touching officialOutDir: enforces completeness, TIFF structure/dimensions/bit-depth, metadata
// dimensions, and exact per-slice SHA-256 regardless of whether the user chose to retain JSON.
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
                                        StagedMetadataAnchor *outMetaAnchor = nullptr,
                                        const helical::ReconBatchExecutionProof *backendProof = nullptr);

// Unified pre-commit target verification & commit/eviction planner shared across overwrite, fresh,
// and resume: verifies canonical slice naming/tails, checks startup snapshot targets, enforces that
// IntactAtStart slices cannot be replaced unless actually recomputed in backendProof, and binds
// expected backup records and incoming records onto CommitEntry.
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
                                  const helical::ReconBatchExecutionProof *backendProof = nullptr);

// Single-pass final directory verification BEFORE deleting _prev_backup/: enforces canonical
// filenames & exact allowedIndices set, and verifies every slice (moved-in and resume-skipped)
// once for regular file, TIFF dimensions/bit-depth/strips, and committed ledger SHA-256.
bool verifyFinalPublishedDirectory(const QString &officialOutDir,
                                   const PublishFinalVerifySpec &spec,
                                   QString *outError);

// Atomically commits commitList + staleEvictions as a single reversible result set:
//   - Pre-normalize: pins staged recon_metadata.json against finalVerify (and metaAnchor) before normalizing outputDir;
//   - Phase 0: pre-flight type, permission, and startup target checks;
//   - Phase 1: reversible evacuation into _prev_backup/ with post-move backup verification;
//   - Phase 2: no-replace move of staged outputs into officialOutDir;
//   - Phase 3: single-pass final slice + canonical index set + published metadata check BEFORE deleting
//     _prev_backup/ (rolls back completely on any mismatch, preserving prior volume & external files).
bool publishStagedResultSetTransactionally(const QString &stageDir,
                                           const QString &officialOutDir,
                                           const std::vector<CommitEntry> &commitList,
                                           const std::vector<EvictEntry> &staleEvictions,
                                           bool publishMetadata,
                                           QString *outPublishedMetaPath,
                                           QString *outError,
                                           int *outResidualCount,
                                           const PublishFinalVerifySpec &finalVerify = {},
                                           const std::function<void()> &beforePhase1Hook = {});

// Optional deterministic test synchronization hook invoked inside LeapReconBatch's per-view
// projection read loop (slabIdx, viewIdx, beforeStreamNext) to inject mid-slab cancellation
// without sleep timers.
void setLeapBatchProjectionLoopHookForTest(std::function<void(int slabIdx, int viewIdx, bool beforeStreamNext)> hook);

} // namespace ct::recon::detail
