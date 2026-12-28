#pragma once

#include "AreaFrameStream.h"

namespace ct::acq {

void configureFlight(ScanRecipe &, const DetectorSnapshot &, const std::vector<FlightCalibration> &);
ErrorInfo validateFlightDevices(const ScanRecipe &, const MotionSnapshot &, const SourceSnapshot &,
                                const DetectorSnapshot &, const std::vector<FlightCalibration> &);
bool validContinuousPlan(const ScanRecipe &, const ContinuousTiming &);

struct ReceiptStamp {
    int modeId;
    std::uint64_t epoch, sequence;
    std::int64_t timeNs;
};

// Single consumer, one acquisition epoch. Both replay and detector input use
// this same cursor. Only a missing future sample can be retried.
class ContinuousTrajectory {
public:
    ContinuousTrajectory(const ScanRecipe &recipe, ContinuousTiming timing, std::uint64_t epoch, bool preRoll=false);
    PoseStatus push(PoseSample feedback);
    PoseEstimate match(ReceiptStamp stamp);
    PoseStatus finish();
    PoseStatus status() const { return status_; }
    double maxAngleErrorDeg() const { return angleError_; }
    double maxLiftErrorMm() const { return liftError_; }

private:
    ScanRecipe recipe_;
    ContinuousTiming timing_;
    std::uint64_t epoch_;
    FramePoseAssociator history_;
    PoseStatus status_ = PoseStatus::Accepted;
    std::optional<PoseSample> origin_;
    std::uint32_t count_ = 0;
    double angleError_ = 0, liftError_ = 0;
    const bool preRoll_;
    double phase_ = 0;
    std::int64_t firstFeedback_ = 0;
};

// Passive acquisition worker input. No motion, beam or detector commands.
// Accepted = feedback only or discarded lead-in frame. WaitingForFeedback = pending frame, no extrapolation.
// Estimated = drain take() before submitting another. Complete and errors are final.
class ContinuousFrameStream {
public:
    ContinuousFrameStream(const ScanRecipe &recipe, ContinuousTiming timing,
                          std::uint64_t detectorEpoch, std::uint64_t motionEpoch, bool preRoll=false);
    PoseStatus feedback(const MotionSnapshot &snapshot);
    PoseStatus submit(ImageFrame frame, int modeId);
    std::optional<ImageFrame> take();
    PoseStatus finish();

private:
    PoseStatus advance();
    PoseStatus fail(PoseStatus reason);

    ContinuousTrajectory trajectory_;
    const std::uint64_t motionEpoch_;
    AreaFrameStream input_;
    const AreaScanRoi roi_;
    const bool helical_;
    std::optional<ImageFrame> pending_;
    ReceiptStamp receipt_{};
    PoseStatus state_;
    bool ready_ = false;
};

} // namespace ct::acq
