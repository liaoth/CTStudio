#include "AreaFrameStream.h"

namespace ct::acq {

PoseStatus areaMotionStatus(const MotionSnapshot &s, std::uint64_t epoch, bool helical) {
    if (!epoch || s.connectionEpoch != epoch) return PoseStatus::InvalidEpoch;
    if (s.connection != ConnectionState::Connected || s.quality != DataQuality::Fresh ||
        s.reconnectPending || s.commandStateUnknown || s.monitoringDegraded)
        return PoseStatus::InvalidFeedback;
    if (helical && !s.verifiedSzDzLink()) return PoseStatus::CouplingDrift;
    const auto *tr = s.axis(AxisId::TR);
    if (!tr || !tr->configured || !tr->enabled || !tr->homed || tr->faulted ||
        tr->quality != DataQuality::Fresh || !std::isfinite(tr->position))
        return PoseStatus::InvalidFeedback;
    return PoseStatus::Accepted;
}

PoseStatus AreaFrameStream::accept(const ImageFrame &frame, int modeId) {
    const auto &id = frame.identity;
    if (frame.recordingOverflowAfter) return PoseStatus::FrameOverflow;
    if (!epoch_ || id.acquisitionEpoch != epoch_ || modeId != mode_ || !id.sequence)
        return PoseStatus::FrameIdentityChanged;
    if (id.detectorId != DetectorId::D4343 || id.pairId != pair_ ||
        frame.association.triggerId || frame.association.trusted ||
        frame.timing.origin != TimestampOrigin::HostReceiptOnly ||
        frame.timing.timeSynchronized || (map_ && *map_ != frame.imageMap))
        return PoseStatus::FrameIdentityChanged;
    if (map_ && lastHardwareSequence_.has_value() != id.deviceHardwareSequence.has_value())
        return PoseStatus::FrameIdentityChanged;
    if (lastHardwareSequence_ && id.deviceHardwareSequence &&
        !nextFrameSequence(*lastHardwareSequence_, *id.deviceHardwareSequence))
        return PoseStatus::SequenceGap;
    if (!frame.valid || !frame.pixels || !frame.imageMap.valid() ||
        frame.format != PixelFormat::Mono16LittleEndian || frame.validBits < 1 || frame.validBits > 16 ||
        frame.width != frame.imageMap.w || frame.height != frame.imageMap.h ||
        frame.strideBytes != std::size_t(frame.width) * sizeof(std::uint16_t) ||
        frame.pixels->size() != std::size_t(frame.width) * frame.height ||
        (roi_.enabled && !roi_.fitsIn(frame.width, frame.height)))
        return PoseStatus::InvalidFrame;
    if (sequence_ && !nextFrameSequence(sequence_,id.sequence)) return PoseStatus::SequenceGap;
    if (frame.timing.hostMonotonic <= received_) return PoseStatus::InvalidTime;
    sequence_ = id.sequence;
    received_ = frame.timing.hostMonotonic;
    map_ = frame.imageMap;
    lastHardwareSequence_ = id.deviceHardwareSequence;
    return PoseStatus::Accepted;
}

} // namespace ct::acq
