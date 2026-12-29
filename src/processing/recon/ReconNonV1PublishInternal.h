#pragma once

// Internal staging verifier and transactional publish contracts for non-v1 offline
// reconstruction guard. Strictly widget-free (Qt6::Core only).

#include "processing/helical/OfflineSlabLedger.h"
#include "processing/recon/ReconTypes.h"

#include <QDir>
#include <QString>

#include <atomic>
#include <functional>
#include <map>
#include <vector>

namespace ct::recon::detail {

inline QString sliceTiffName(const QString &prefix, int index) {
    return QStringLiteral("%1%2.tiff").arg(prefix).arg(index, 5, 10, QLatin1Char('0'));
}

inline QString sliceTiffPath(const QString &dir, const QString &prefix, int index) {
    return QDir(dir).filePath(sliceTiffName(prefix, index));
}

// Target state captured at resume startup so publish can strictly distinguish pre-start
// damage (repairable if still unchanged) from mid-run external modifications (conflict!).
enum class ResumeTargetState {
    UncommittedAtStart = 0, // Absent and not committed in prior ledger -> NEVER overwrite
    MissingAtStart = 1,     // Committed in prior ledger but absent at start -> repair only if still absent
    IntactAtStart = 2,      // Committed in prior ledger and verified intact at start -> must remain unchanged
    CorruptAtStart = 3      // Committed in prior ledger but corrupt at start -> repair only if exact corrupt bytes unchanged
};

struct ResumeSliceSnapshot {
    ResumeTargetState state = ResumeTargetState::UncommittedAtStart;
    bool hasExpectedRecord = false;
    helical::CommittedSliceRecord expectedRecord;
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
    bool requireExistsForBackup = false;
    helical::CommittedSliceRecord expectedBackupRecord;
};

struct EvictEntry {
    QString dst;
    QString name;
    bool verifyBackupRecord = false;
    bool requireExistsForBackup = false;
    helical::CommittedSliceRecord expectedBackupRecord;
};

// Verifies `path` is either absent or strictly a regular file (never directory/symlink/junction/device).
bool checkPathIsRegularOrAbsent(const QString &path, bool *outExistsAsRegular, QString *outError);

bool hasPriorOwnedArtifacts(const QString &outputDir, const QString &filePrefix);
bool readLedgerFromFile(const QString &metaPath, helical::OfflineSlabLedger *outLedger);
bool recordsEqual(const helical::CommittedSliceRecord &a, const helical::CommittedSliceRecord &b);

// Collects ledger-owned stale tail slices (index >= expectedNz) for overwrite mode.
// Rejects any extra tail file not provably matching `priorLedger` (or non-regular) and attaches
// `expectedBackupRecord` so Phase 1 post-evacuation backup verification is TOCTOU-proof.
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
// touching officialOutDir: enforces completeness, TIFF structure/dimensions/bit-depth, and
// exact per-slice SHA-256 regardless of whether the user chose to retain JSON in officialOutDir.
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
                                        QString *outError);

// Unified pre-commit target verification & commit/eviction planner shared across overwrite and resume:
//   - Overwrite: re-verifies full stale-tail set against priorLedger right before commit (catching
//     mid-run tail swaps and newly dropped extra tail files) and binds expected records onto evictions.
//   - Resume: verifies every IntactAtStart/CorruptAtStart slice & prior metadata against startup snapshot
//     so mid-run external replacements fail cleanly without overwriting external files.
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
                                  QString *outError);

// Atomically commits commitList + staleEvictions as a single reversible result set, verifying
// post-evacuation backup SHA-256 inside _prev_backup/ and refusing to recursively delete backup
// directories if any conflict restoration fails.
bool publishStagedResultSetTransactionally(const QString &stageDir,
                                           const QString &officialOutDir,
                                           const std::vector<CommitEntry> &commitList,
                                           const std::vector<EvictEntry> &staleEvictions,
                                           bool publishMetadata,
                                           QString *outPublishedMetaPath,
                                           QString *outError,
                                           int *outResidualCount,
                                           const std::function<void()> &beforePhase1Hook = {});

} // namespace ct::recon::detail
