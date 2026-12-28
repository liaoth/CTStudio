#pragma once

#include <cmath>
#include <cstdint>
#include <deque>
#include <optional>

namespace ct::acq {

// All samples use the same monotonic host clock. push() takes unwrapped angles.
// Receipt time can support a diagnostic replay, never a measured exposure pose.
struct PoseSample {
    std::int64_t timeNs;
    double trDeg, szMm, dzMm, txMm;
};
enum class PoseStatus {
    Estimated, MissingBracket, InvalidTime, SequenceGap, InvalidFeedback, InvalidPolicy,
    StaleFeedback, RotationMismatch, CouplingDrift, TranslationDrift,
    WaitingForFeedback, FrameIdentityChanged, InvalidFrame, AngleDeviation,
    LiftDeviation, InvalidPlan, InvalidEpoch, IncompleteScan, FrameOverflow, Accepted, Complete
};
const char *poseFailureName(PoseStatus);
struct PosePolicy {
    std::int64_t latencyNs, maxGapNs;
    int direction;
    double maxAngleStepDeg, maxLinkErrorMm, maxTxDriftMm;
};
inline bool nextFrameSequence(std::uint64_t previous, std::uint64_t current) {
    return current > previous && current - previous == 1;
}
struct PoseEstimate {
    PoseStatus status;
    std::optional<PoseSample> sample;
    std::int64_t bracketEndNs = 0;
    bool publishable() const noexcept { return false; }
};

class FramePoseAssociator {
public:
    explicit FramePoseAssociator(PosePolicy policy) : policy_(policy) {}

    // Unlike the low-level append, check every intermediate sample, including
    // motion between two frames which will never be interpolation endpoints.
    PoseStatus pushWrapped(PoseSample s, double startDeg, double targetTx) {
        if (!finite(s)) return PoseStatus::InvalidFeedback;
        if (std::abs(s.txMm - targetTx) > policy_.maxTxDriftMm) return PoseStatus::TranslationDrift;
        if (history_.empty()) {
            s.trDeg = startDeg + std::remainder(s.trDeg - startDeg, 360.0);
        } else {
            const auto &last = history_.back();
            const auto delta = std::remainder(s.trDeg - last.trDeg, 360.0);
            s.trDeg = last.trDeg + delta;
            const auto status = checkSegment(last, s);
            if (status != PoseStatus::Accepted) return status;
            if (std::abs((s.dzMm - s.szMm) - (last.dzMm - last.szMm)) > policy_.maxLinkErrorMm)
                return PoseStatus::CouplingDrift;
        }
        return push(s) ? PoseStatus::Accepted : PoseStatus::InvalidFeedback;
    }

    // A new object is required per acquisition epoch. A broken feedback stream
    // cannot be bridged by interpolation across its gap.
    bool push(PoseSample s) {
        if (invalid_ || !finite(s) ||
            (!history_.empty() && s.timeNs <= history_.back().timeNs)) {
            invalid_ = true;
            return false;
        }
        if (history_.empty()) {
            dzMinusSz_ = s.dzMm - s.szMm;
            tx_ = s.txMm;
        }
        history_.push_back(s);
        if (history_.size() > 2048) history_.pop_front();
        return true;
    }

    PoseEstimate associate(std::uint64_t seq, std::int64_t receiptNs, bool allowWait = false) {
        const auto &p = policy_;
        if (p.latencyNs < 0 || p.maxGapNs <= 0 || (p.direction != 1 && p.direction != -1) ||
            !positive(p.maxAngleStepDeg) || !positive(p.maxLinkErrorMm) || !positive(p.maxTxDriftMm))
            return {PoseStatus::InvalidPolicy, {}};
        if (invalid_) return {PoseStatus::InvalidFeedback, {}};
        if (receiptNs <= p.latencyNs || receiptNs <= lastReceipt_) return {PoseStatus::InvalidTime, {}};
        if (lastSeq_ && !nextFrameSequence(*lastSeq_, seq))
            return {PoseStatus::SequenceGap, {}};
        const auto t = receiptNs - p.latencyNs;
        if (!history_.empty() && t < history_.front().timeNs)
            return {PoseStatus::MissingBracket, {}};
        if (history_.size() < 2 || t > history_.back().timeNs)
            return {allowWait ? PoseStatus::WaitingForFeedback : PoseStatus::MissingBracket, {}};
        while (history_.size() > 2 && history_[1].timeNs < t) history_.pop_front();
        const auto &a = history_[0], &b = history_[1];
        const auto status = checkSegment(a, b);
        if (status != PoseStatus::Accepted) return {status, {}};
        const auto u = static_cast<double>(t - a.timeNs) / (b.timeNs - a.timeNs);
        PoseSample result{t, std::lerp(a.trDeg,b.trDeg,u), std::lerp(a.szMm,b.szMm,u),
                         std::lerp(a.dzMm,b.dzMm,u), std::lerp(a.txMm,b.txMm,u)};
        if (lastAngle_ && !validRotation(result.trDeg - *lastAngle_))
            return {PoseStatus::RotationMismatch, {}};
        lastSeq_ = seq;
        lastReceipt_ = receiptNs;
        lastAngle_ = result.trDeg;
        return {PoseStatus::Estimated, result, b.timeNs};
    }
private:
    PoseStatus checkSegment(const PoseSample &a, const PoseSample &b) const {
        if (b.timeNs <= a.timeNs || b.timeNs - a.timeNs > policy_.maxGapNs)
            return PoseStatus::StaleFeedback;
        if (!validRotation(b.trDeg - a.trDeg)) return PoseStatus::RotationMismatch;
        for (const auto *s : {&a, &b}) {
            if (!linked(*s)) return PoseStatus::CouplingDrift;
            if (std::abs(s->txMm - tx_) > policy_.maxTxDriftMm) return PoseStatus::TranslationDrift;
        }
        return PoseStatus::Accepted;
    }
    static bool finite(const PoseSample &s) {
        return s.timeNs > 0 && std::isfinite(s.trDeg) && std::isfinite(s.szMm) &&
               std::isfinite(s.dzMm) && std::isfinite(s.txMm) && std::isfinite(s.dzMm - s.szMm);
    }
    bool validRotation(double delta) const {
        return delta * policy_.direction > 0 && std::abs(delta) <= policy_.maxAngleStepDeg;
    }
    bool linked(const PoseSample &s) const {
        return std::abs((s.dzMm - s.szMm) - dzMinusSz_) <= policy_.maxLinkErrorMm;
    }
    static bool positive(double v) { return std::isfinite(v) && v > 0; }
    PosePolicy policy_;
    std::deque<PoseSample> history_;
    std::optional<std::uint64_t> lastSeq_;
    std::optional<double> lastAngle_;
    std::int64_t lastReceipt_ = 0;
    double dzMinusSz_ = 0, tx_ = 0;
    bool invalid_ = false;
};
} // namespace ct::acq
