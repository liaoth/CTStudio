#pragma once

#include "FramePoseAssociator.h"
#include "SampleFrameTypes.h"
#include "ScanRecipeTypes.h"

namespace ct::acq {

// One cursor per free-running detector start. Account for every physical frame,
// including travel and discarded frames, before assigning logical sample numbers.
class AreaFrameStream {
public:
    AreaFrameStream(const ScanRecipe &r, std::uint64_t epoch)
        : epoch_(epoch), mode_(r.detectorModeId), pair_(r.pair), roi_(r.areaRoi) {}
    PoseStatus accept(const ImageFrame &frame, int modeId);
private:
    std::uint64_t epoch_, sequence_ = 0;
    int mode_;
    PairId pair_;
    AreaScanRoi roi_;
    SteadyClock::time_point received_{};
    std::optional<DetectorImageMap> map_;
    std::optional<std::uint64_t> lastHardwareSequence_;
};

PoseStatus areaMotionStatus(const MotionSnapshot &s, std::uint64_t epoch, bool helical);

// Host receipt cannot establish exposure start. Drain the first in-flight
// frame as well as queued pre-settle frames before counting recipe discards.
class StepFrameWindow {
public:
    StepFrameWindow(SteadyClock::time_point settled, std::uint32_t discard)
        : settled_(settled), remaining_(std::uint64_t(discard) + 1) {}
    bool select(SteadyClock::time_point received) {
        if (received <= settled_) return false;
        if (!remaining_) return true;
        --remaining_;
        return false;
    }
private:
    SteadyClock::time_point settled_;
    std::uint64_t remaining_;
};
} // namespace ct::acq
