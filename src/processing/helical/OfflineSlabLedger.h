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

struct OfflineSlabLedger {
    QString runGeneration;
    std::map<int, CommittedSliceRecord> committedSlices;
};

// Generates a unique hex runGeneration token for a fresh overwrite/new batch run.
QString generateOfflineRunGeneration();

// Computes exact file byte size and lowercase SHA-256 hex digest of a file on disk.
bool computeSliceFileRecord(const QString &path,
                            CommittedSliceRecord *outRecord,
                            QString *error = nullptr);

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

} // namespace ct::helical
