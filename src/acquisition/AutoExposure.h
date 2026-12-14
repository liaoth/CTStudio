#pragma once

#include "DomainTypes.h"
#include <QJsonObject>
#include <QString>
#include <atomic>
#include <functional>
#include <memory>
#include <vector>

namespace ct::acq::aeos {

enum class Mode { Automatic, SemiAutomatic };
enum class Search { Quick, Complete };
enum class State { Idle, Preparing, Ready, Searching, NeedsRegions, NeedsReview,
                   Completed, Indeterminate, Cancelled, Fault, Unavailable, NoSolution };
enum class Proof { NotEstablished, LowestVerified, ExhaustiveOnConfiguredGrid };
QString stateText(State state);

struct Rect {
    int x = 0, y = 0, width = 0, height = 0;
    bool operator==(const Rect &) const = default;
};
struct Regions {
    Rect air, object;
    std::uint64_t frameEpoch = 0;
    std::uint64_t version = 0;
    bool userConfirmedStationary = false;
};
struct Reference {
    int width = 0, height = 0;
    double currentMicroAmp = 0;
    std::vector<float> dark, flat;
    std::vector<std::uint8_t> bad;
};
// Models and thresholds describe a fixed, independently validated reconstruction
// protocol. Projection temporal SNR is never substituted for CT SNR or defect CNR.
struct QualityNode {
    double kv = 0, minTransmission = 0, maxTransmission = 1;
    double minCurrentMicroAmp = 0, maxCurrentMicroAmp = 0;
    double meanAttenuationLower = 0, contrastDeltaLower = 0, contrastRatioLower = 0;
    double noiseA = 0, noiseB = 0, noiseFloor = 0, varianceFactor = 1;
    double resolutionUmUpper = 0, focalSpotUmUpper = 0;
    QString referenceFile, referenceSha256;
    double referenceCurrentMicroAmp = 0;
};
struct Profile {
    QString id, version, digest, sourceSerial, detectorSerial, geometryVersion;
    QString validationEvidence, approvedBy, expiresUtc, reconstructionProtocol;
    bool simulationOnly = true;
    PairId pair = PairId::P300_AREA;
    int detectorModeId = 0, filterSlot = 1, averageFrames = 1;
    int projectionCount = 36;
    double scanSpanDeg = 360;
    FocalSpot focalSpot = FocalSpot::Small;
    double rateHz = 10, collimatorHorizMm = 100, collimatorVertMm = 100;
    double minSnr = 0, minCnr = 0, minContrast = 0, maxResolutionUm = 0;
    double minTransmission = 0.10, saturationLevel = 65535, linearLimit = 58000;
    double maxObjectTransmission = 0.95;
    double minMeasurableSignal = 0, maxTargetPowerW = 0;
    double currentStepMicroAmp = 0, currentToleranceMicroAmp = 0, voltageToleranceKv = 0;
    double airConsistencyTolerance = 0, maxAirVariationRatio = 0;
    double modelRelativeTolerance = 0;
    int localWindow = 5, minRoiPixels = 25, sampleFrames = 8, discardFrames = 0;
    int minLowSignalAreaPixels = 4; // calibrated connected low-signal patch size
    int stableTimeMs = 0, frameTimeoutMs = 2000, commandTimeoutMs = 5000;
    double angleStepDeg = 15, motionSpeedDegPerSec = 10;
    bool allowFlatWithoutAir = false;
    bool certifiedStationaryWithoutEncoder = false;
    std::vector<QualityNode> nodes;
};
struct Metrics {
    bool measurable = false, qualityPassed = false;
    bool measured = true;
    bool assessmentConclusive = false;
    bool validStatistics = false; // separates bad ROI/context from a valid but underexposed measurement
    double voltageKv = 0, currentMicroAmp = 0, powerW = 0;
    double minTransmission = 0, minSignal = 0, maxRaw = 0;
    double maxTransmission = 0; // largest material-window transmission; air windows excluded
    double minTransmissionLower = 0;
    double temporalSnr = 0, predictedCtSnrLower = 0, predictedCtCnrLower = 0;
    double predictedContrastLower = 0, resolutionUmUpper = 0, focalSpotUmUpper = 0;
    std::uint64_t saturatedPixels = 0, validObjectPixels = 0;
    QString reason;
};
struct Position {
    QString id;
    std::optional<double> actualAngleDeg;
    Regions regions;
    bool userDeclared = false;
    bool verified = false;
};
struct Measurement {
    QString positionId;
    QString purpose; // pilot / scout / search / verification / manual-review
    QString rawRunId;
    std::uint64_t firstSampleSequence = 0;
    int frameCount = 0;
    std::uint64_t parameterGeneration = 0;
    std::uint64_t detectorContextRevision = 0;
    Regions regions;
    std::optional<double> actualAngleDeg;
    Metrics metrics;
};
struct Candidate {
    double voltageKv = 0, currentMicroAmp = 0, powerW = 0;
    bool verified = false;
    std::vector<QString> verifiedPositions;
};
struct Request {
    Mode mode = Mode::SemiAutomatic;
    Search search = Search::Quick;
    QString profileId;
    double initialVoltageKv = 120;
    std::chrono::milliseconds budget{180000};
    std::optional<double> minVoltageKv, maxVoltageKv;
};
struct Result {
    Mode mode=Mode::SemiAutomatic;
    Search search=Search::Quick;
    std::int64_t budgetMs=0,elapsedMs=0;
    bool gridCovered=false,budgetExhausted=false;
    QString sessionId, profileId, profileDigest, scope, reason;
    bool simulationOnly = true;
    State state = State::Idle;
    Proof powerProof = Proof::NotEstablished, voltageProof = Proof::NotEstablished;
    std::optional<Candidate> recommended, minimumVoltage;
    std::vector<Position> positions;
    std::vector<Measurement> measurements;
    std::vector<double> searchedVoltages;
    QString reportDirectory;
    std::vector<QString> evidenceRuns;
};
struct Snapshot {
    bool parametersApplied = false;
    std::optional<Request> request;
    bool working = false;
    State state = State::Idle;
    QString message, sessionId;
    int progress = 0;
    std::uint64_t revision = 0;
    std::optional<ImageFrame> referenceFrame;
    std::optional<Regions> suggestedRegions;
    std::vector<Position> positions;
    Result result;
};

QString validateProfile(const Profile &profile);
QString profileDigest(const Profile &profile);
QJsonObject profileDocument(const Profile &profile);
bool loadProfile(const QString &path, Profile *out, QString *error);
bool saveProfile(const QString &path, const Profile &profile, QString *error);
Profile simulationProfile(const PairProfile &pair);
bool saveReference(const QString &path, const Reference &ref, QString *error);
bool loadReference(const QString &path, double currentMicroAmp,
                   const QString &sha256, Reference *out, QString *error);
Reference simulationReference(int width, int height, double kv, double currentMicroAmp);
// Shared by simulated detector output and independent analytic tests.
std::vector<std::uint16_t> simulateProjection(int width, int height, double kv,
    double currentMicroAmp, double angleDeg, std::uint64_t sequence);
QString validateRegions(const Regions &regions, int width, int height, const Profile &profile);
std::optional<Regions> detectRegions(const ImageFrame &frame, const Reference &reference,
                                    const Profile &profile, QString *error);
Metrics analyze(const std::vector<ImageFrame> &frames, const Reference &reference,
                const Regions &regions, const Profile &profile);
Metrics predictAtCurrent(const Metrics &probe, double currentMicroAmp, const Profile &profile);
std::vector<double> voltageOrder(const Profile &profile, const Request &request);
std::vector<double> legalCurrents(const Profile &profile, double kv);
// Pure search: acquisition callback is supplied by the session or a test fixture.
using Measure = std::function<std::optional<Metrics>(double, double, const QString &)>;
Result search(const Profile &profile, const Request &request,
              const std::vector<Position> &positions, const Measure &measure,
              const std::function<bool()> &cancelled,
              const std::function<void(int, const QString &)> &progress = {},
              const std::vector<Measurement> &seedMeasurements = {});
QJsonObject resultJson(const Result &result);
// Input: measured CT ROI statistics exported from the approved reconstruction
// pipeline, with independent fit/validation records and reference-image hashes.
bool buildProfile(const QString &manifestPath, const QString &outputPath, QString *error);

} // namespace ct::acq::aeos
