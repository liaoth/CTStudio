#pragma once

#include "processing/recon/ReconSessionTypes.h"

#include <QHash>
#include <QString>

#include <map>
#include <memory>

namespace ct::recon {

// Online/Offline unified projection source reading B-side local ctstudio-recon-session/v1 files:
//   - scan_session.json
//   - projections.committed.jsonl (with half-written trailing line tolerance & dedup/conflict checks)
//   - session_final.json
// Strictly read-only, zero network/hardware dependencies, decoupled from session Processed progress.
class CommittedStreamProjectionSource final : public IProjectionSource {
public:
    explicit CommittedStreamProjectionSource(
        PrincipalPointResolutionMode ppMode = PrincipalPointResolutionMode::RequireExplicit) noexcept
        : ppMode_(ppMode) {}

    bool open(const QString &runDir, QString *error) override;
    bool open(const QString &runDir, PrincipalPointResolutionMode ppMode, QString *error);
    bool refresh(ProjectionSourceWatermark *outWatermark, QString *error) override;

    ReconSessionHeader header() const override { return header_; }
    ProjectionSourceWatermark watermark() const override { return watermark_; }
    bool isLegacyOfflineOnly() const noexcept override { return false; }

    bool readProjectionRecord(int projectionIndex1Based,
                              CommittedProjectionRecord *outRec,
                              QString *error) const override;
    bool loadProjectionPixels(int projectionIndex1Based,
                              std::vector<float> *outPixels,
                              QString *error) const override;
    bool loadFrozenDarkField(std::vector<float> *outDark, QString *error) const override;
    bool loadFrozenFlatField(std::vector<float> *outFlat, QString *error) const override;
    FinalManifestVerification verifyFinalManifestIntegrity(bool verifyImageFilesSha256 = true) const override;

    // Convenience check for whether a directory follows ctstudio-recon-session/v1.
    static bool isSessionV1Directory(const QString &dir);

private:
    bool loadImageFileBySpec(const QString &relPath,
                             const QString &pixelFormat,
                             const QString &storageContainer,
                             int width,
                             int height,
                             int headerBytes,
                             bool bigEndian,
                             std::vector<float> *outPixels,
                             QString *error) const;
    void recomputeWatermark();
    void checkFinalManifest();

    QString runDir_;
    PrincipalPointResolutionMode ppMode_ = PrincipalPointResolutionMode::RequireExplicit;
    ReconSessionHeader header_;
    ProjectionSourceWatermark watermark_;
    qint64 lastParsedJsonlOffset_ = 0;
    QString lastParsedPrefixSha256_;
    bool jsonlObserved_ = false;
    std::map<int, CommittedProjectionRecord> recordsByIndex_;
    int untrustedCount_ = 0;
    int outOfToleranceCount_ = 0;
};

// Offline projection source supporting BOTH ctstudio-recon-session/v1 directories
// and all legacy directories (.rvct / header.ini / output-geometry.json + Angles.csv / TIFF / RAW).
class OfflineDatasetProjectionSource final : public IProjectionSource {
public:
    explicit OfflineDatasetProjectionSource(
        bool forceRawBinary = false,
        PrincipalPointResolutionMode ppMode = PrincipalPointResolutionMode::RequireExplicit);

    bool open(const QString &runDir, QString *error) override;
    bool refresh(ProjectionSourceWatermark *outWatermark, QString *error) override;

    ReconSessionHeader header() const override;
    ProjectionSourceWatermark watermark() const override;
    bool isLegacyOfflineOnly() const noexcept override { return !v1Delegate_; }

    bool readProjectionRecord(int projectionIndex1Based,
                              CommittedProjectionRecord *outRec,
                              QString *error) const override;
    bool loadProjectionPixels(int projectionIndex1Based,
                              std::vector<float> *outPixels,
                              QString *error) const override;
    bool loadFrozenDarkField(std::vector<float> *outDark, QString *error) const override;
    bool loadFrozenFlatField(std::vector<float> *outFlat, QString *error) const override;
    FinalManifestVerification verifyFinalManifestIntegrity(bool verifyImageFilesSha256 = true) const override;

    const ReconDatasetInfo &legacyDatasetInfo() const noexcept { return legacyInfo_; }

private:
    bool forceRawBinary_ = false;
    PrincipalPointResolutionMode ppMode_ = PrincipalPointResolutionMode::RequireExplicit;
    std::unique_ptr<CommittedStreamProjectionSource> v1Delegate_;
    ReconDatasetInfo legacyInfo_;
    ReconSessionHeader legacyHeader_;
    ProjectionSourceWatermark legacyWatermark_;
    std::vector<CommittedProjectionRecord> legacyRecords_;
};

} // namespace ct::recon
