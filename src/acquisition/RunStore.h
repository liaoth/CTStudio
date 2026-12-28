#pragma once

#include "DomainTypes.h"

#include <filesystem>
#include <memory>
#include <string>
#include <vector>

class QJsonObject;

namespace ct::acq {

struct RunSessionSnapshotInfo {
    SourceSnapshot source;
    DetectorSnapshot detector;
    MotionSnapshot motion;
    CollimatorSnapshot collimator;
    FilterSnapshot filter;
    InterlockSnapshot safety;
    PairProfile pairProfile;
    GeometryConfig geometry;
    CalibrationRecord calibration;
    std::filesystem::path stationProject;
};

struct DerivedImageArtifact {
    std::string artifactName; // e.g. "averaged-dr", "line-dr-stitched", "sinogram-slice-0"
    std::string algorithmVersion = "v1.0";
    int width = 0;
    int height = 0;
    int validBits = 16;
    std::uint32_t sourceSampleCount = 0;
    std::vector<std::uint16_t> pixels;
};

// Section 10.2 & 10.3: Self-contained Run Directory Package & Crash Recovery.
// Layout:
//   <projectRoot>/
//     project.json
//     runs/<runId>/
//       manifest.json
//       recipe.json
//       devices.json
//       geometry.json
//       calibration.json
//       events.jsonl
//       references/
//       data/chunk-000001.bin
//       index/samples-000001.jsonl
//       derived/
class RunStore final {
public:
    explicit RunStore(std::size_t chunkTargetBytes = 8ULL * 1024ULL * 1024ULL);
    ~RunStore();

    ErrorInfo createRun(const std::filesystem::path &projectRoot,
                        const std::string &runId,
                        const ScanRecipe &frozenRecipe,
                        const RunSessionSnapshotInfo &snapshots,
                        std::uint64_t plannedSamples);

    ErrorInfo appendFrame(const ImageFrame &frame);
    ErrorInfo appendLineBlock(const LineBlock &block);
    ErrorInfo recordEvent(const std::string &eventType,
                          const std::string &details);

    ErrorInfo writeReferenceFrame(const std::string &refName,
                                  int width, int height,
                                  const std::vector<std::uint16_t> &pixels);
    ErrorInfo writeDerivedArtifact(const DerivedImageArtifact &artifact);
    // Fixed filename, versioned sidecar. Frames retain their per-measurement
    // actual exposure context; this is explicitly not a constant-exposure scan.
    ErrorInfo writeAutoExposureReport(const QJsonObject &report);

    // Flushes any buffered `.part` chunk, computes CRC32 + SHA-256, renames to `.bin`,
    // and atomically updates `manifest.json` ONLY at chunk commit boundaries!
    ErrorInfo flushAndCommitChunk();

    ErrorInfo finalizeCompleted(const RunCounts &finalCounts);
    ErrorInfo finalizeNonCompleted(RunState terminalState,
                                   const RunCounts &counts,
                                   const std::string &reason,
                                   const ErrorInfo &err = {});

    std::filesystem::path currentRunDirectory() const;
    std::uint64_t committedSampleCount() const;
    std::size_t committedChunkCount() const;

    // Test fault-injection hook for T18 (disk full / write error)
    void rollbackUncommitted();
    void relocateToCopy(const std::filesystem::path &directory);
    void injectWriteFailure(bool fail);
    enum class CreateFailure { None, Manifest, FirstIndex };
    void injectCreateFailureForTest(CreateFailure stage);

    // Startup crash/power-loss recovery scanner (Section 10.3 / T19):
    // Marks unfinished runs as Interrupted without deleting diagnostic `.part` files
    // and never promotes half-written tail chunks into committed manifests.
    static std::vector<RunSummary> inspectAndRecoverProject(
        const std::filesystem::path &projectRoot,
        const std::string &excludeActiveRunId = {});

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
