#pragma once

// Atomic per-slab slice ownership ledger for offline batch CT reconstruction resume.
// Shared by unified CBCT/Fan/CL (LeapReconBatch) and native Helical (HelicalEngine) pipelines.
// Widget-free (Qt6::Core only).

#include "processing/helical/HelicalTypes.h"

#include <QJsonObject>
#include <QString>

#include <map>
#include <utility>
#include <vector>

namespace ct::helical {

struct CommittedSliceRecord {
    qint64 byteSize = -1;
    QString sha256;
};

// Version 2 binds verified U16 auto-window estimation with tight relative span tolerance (no 1e-5f floor),
// ensuring both v0 (legacy) and v1 (prior loose-tolerance upgrade) dirs are strictly re-verified.
inline constexpr int kVerifiedAutoWindowVersion = 2;

struct OfflineSlabLedger {
    QString runGeneration;
    int autoWindowVerificationVersion = 0; // >= kVerifiedAutoWindowVersion when verified with tight U16 tolerance
    std::map<int, CommittedSliceRecord> committedSlices;
};

struct OfflineLedgerBindingContext {
    QString jobSignature;
    QString projectionContentDigest;
    int sliceWidth = 0;
    int sliceHeight = 0;
    int totalSlices = 0;
    int bitDepth = 16;
    float floatMin = 0.0f;
    float floatMax = 1.0f;
};

// Generates a unique hex runGeneration token for a fresh overwrite/new batch run.
QString generateOfflineRunGeneration();

// Computes exact file byte size and lowercase SHA-256 hex digest of a file on disk.
bool computeSliceFileRecord(const QString &path,
                            CommittedSliceRecord *outRecord,
                            QString *error = nullptr);

// Verifies that an on-disk file exactly matches expectedRecord (byteSize + SHA-256).
bool verifyFileMatchesRecord(const QString &path,
                             const CommittedSliceRecord &expectedRecord,
                             QString *error = nullptr);

// Computes cryptographic seal binding jobSignature, projectionContentDigest, runGeneration,
// dimensions, bitDepth, exact IEEE-754 floatMin/floatMax, and all committedSlices.
QString computeOfflineLedgerSealSha256(const OfflineLedgerBindingContext &ctx,
                                       const OfflineSlabLedger &ledger);

// Parses runGeneration and committedSlices from recon_metadata.json.
// Returns false if runGeneration is empty or committedSlices is absent/malformed.
bool parseOfflineSlabLedgerFromJson(const QJsonObject &root,
                                    OfflineSlabLedger *outLedger,
                                    QString *error = nullptr);

// Attaches runGeneration and committedSlices onto a recon_metadata.json root object.
void writeOfflineSlabLedgerToJson(QJsonObject *root, const OfflineSlabLedger &ledger);

// Atomically persists a full metadata JSON object (including runGeneration & committedSlices).
bool writeMetadataJsonAtomic(const QString &metaPath,
                             const QJsonObject &root,
                             QString *error = nullptr);

// Atomically merges a completed slab's slice records into ioLedger and commits metaPath via QSaveFile.
// Leaves ioLedger unchanged if atomic disk commit fails.
bool commitSlabSlicesToMetadataFile(const QString &metaPath,
                                    const QJsonObject &baseMetadataRoot,
                                    OfflineSlabLedger *ioLedger,
                                    const std::vector<std::pair<int, CommittedSliceRecord>> &newSlices,
                                    QString *error = nullptr);

// Hashes all slices in [zStart, zStart + slabNz) on disk and atomically commits them to metaPath + ioLedger.
bool computeAndCommitSlabSlices(const QString &metaPath,
                                const QJsonObject &baseMetadataRoot,
                                OfflineSlabLedger *ioLedger,
                                const QString &outputDir,
                                const QString &filePrefix,
                                int zStart,
                                int slabNz,
                                QString *error = nullptr);

// Verifies that every slice z in [zStart, zStart + slabNz) is present in ledger.committedSlices,
// passes strict TIFF strip validation, and matches its committed file byteSize + SHA-256 on disk.
bool verifyCommittedSlabOnDisk(const OfflineSlabLedger &ledger,
                               const QString &outputDir,
                               const QString &filePrefix,
                               int zStart,
                               int slabNz,
                               int expectedWidth,
                               int expectedHeight,
                               OutputBitDepth bitDepth);

// Removes any stale recon_metadata.json before an overwrite run with writeMetadataJson == false,
// ensuring old run metadata cannot survive and mislead a later resume.
bool invalidateStaleMetadataForOverwrite(const QString &outputDir, QString *error = nullptr);

// Compares a saved U16 mapping window against a freshly verified auto-estimated window.
bool windowsMatchWithinTolerance(float savedMin, float savedMax, float estMin, float estMax);

// Populates an authoritative in-memory execution proof from the backend's live ledger and
// skipped/recomputed slice index sets so staging verification never trusts disk-only JSON.
void populateExecutionProofFromLedger(ReconBatchExecutionProof *outProof,
                                      const QString &sourceDir,
                                      const QString &jobSig,
                                      const QString &contentDigest,
                                      int nx,
                                      int ny,
                                      int totalSlices,
                                      OutputBitDepth bitDepth,
                                      const OfflineSlabLedger &ledger,
                                      const std::vector<int> &skippedIndices,
                                      const std::vector<int> &recomputedIndices);

// Formats a consistent user-facing rejection message when a legacy auto-window directory mismatches.
QString formatLegacyAutoWindowMismatchError(float savedMin, float savedMax, float estMin, float estMax);

} // namespace ct::helical
