#pragma once

#include "DomainTypes.h"
#include "AutoExposure.h"

#include <filesystem>
#include <memory>
#include <optional>
#include <string>

namespace ct::acq {

// Section 2.2, 10.1 & 10.4: Independent per-pair configuration, versioned
// geometry, and device/mode/parameter-bound calibration catalog.
class CalibrationCatalog final {
public:
    CalibrationCatalog();
    ~CalibrationCatalog();

    void initializeSimulationDefaults(const std::string &s600Serial = "SIM-S600-001",
                                      const std::string &s300Serial = "SIM-XRW300-001",
                                      const std::string &d4343Serial = "SIM-4343HE-001",
                                      const std::string &dlineSerial = "SIM-DLINE-001");
    void updateExpectedSourceSerial(SourceId source, const std::string &serial);
    void updateExpectedDetectorSerial(DetectorId detector, const std::string &serial);
    void updateCalibrationFilterBinding(PairId pair,
                                        int filterSlot,
                                        std::optional<int> detectorModeId = std::nullopt);
    // N3 / A1: Record real detector calibration completion for ONLY the active pair/mode/filter
    // without fabricating flat-field validity on Offset-only runs or touching other pairs.
    void recordDetectorCalibrationResult(PairId pair,
                                         const std::string &sourceSerial,
                                         const std::string &detectorSerial,
                                         int detectorModeId,
                                         int filterSlot,
                                         bool gainCalibration,
                                         double referenceKv);
    bool isCalibrationSynthetic(PairId pair, const std::string &version) const;
    void setPersistencePath(std::filesystem::path path);

    PairProfile pairProfile(PairId pair) const;
    void setPairProfile(const PairProfile &profile);

    std::optional<GeometryConfig> geometry(PairId pair,
                                           const std::string &version) const;
    void upsertGeometry(const GeometryConfig &geom);

    std::optional<CalibrationRecord> calibration(PairId pair,
                                                 const std::string &version) const;
    void upsertCalibration(const CalibrationRecord &cal);

    // Evaluates whether the active pair's calibration & geometry match actual
    // connected device serials, mode, focal spot, filter, aperture, and kV (T01/T07/T20).
    ErrorInfo verifyCompatibility(PairId pair,
                                  const std::string &actualSourceSerial,
                                  const std::string &actualDetectorSerial,
                                  int detectorModeId,
                                  FocalSpot actualFocus,
                                  int actualFilterSlot,
                                  double actualCollimatorHorizMm,
                                  double actualCollimatorVertMm,
                                  double targetKv,
                                  bool requireRealCalibration = false) const;

    // Config persistence with strict formatVersion=1 validation (T22).
    ErrorInfo saveToFile(const std::filesystem::path &path) const;
    ErrorInfo loadFromFile(const std::filesystem::path &path);

    // AEOS profiles are separate versioned files; legacy catalog schema remains readable.
    std::vector<aeos::Profile> autoExposureProfiles(PairId pair) const;
    std::optional<aeos::Profile> autoExposureProfile(const QString &id) const;
    CommandResult importAutoExposureProfile(const QString &path, QString *outId = nullptr);
    CommandResult setAutoExposureProfile(aeos::Profile profile);

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace ct::acq
