#include "MotionAndAuxAdapters.h"

#include <algorithm>
#include <cmath>
#include <mutex>
#include <thread>

namespace ct::acq {
// ===========================================================================
// CollimatorAdapter (COL600)
// ===========================================================================

struct CollimatorAdapter::Impl {
    bool realHw = false;
    bool failFeedback = false;
    mutable std::mutex mutex;
    CollimatorSnapshot snap;

    explicit Impl(bool real) : realHw(real) {
        snap.identity = {"COL600", "TungstenJaws", "COL-600-HV",
                         real ? "H10-Unconfirmed" : "SIM-COL600-01", "1.0",
                         !real, !real};
        snap.supported = !real;
    }
};

CollimatorAdapter::CollimatorAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

CollimatorAdapter::~CollimatorAdapter() = default;

CollimatorSnapshot CollimatorAdapter::snapshot() const {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    return impl_->snap;
}

CommandResult CollimatorAdapter::connect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw) {
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "COL600", "connect",
            "H10 准直钨门电机/叶片映射尚未确认", 0, true);
        return CommandResult::rejected(impl_->snap.lastError);
    }
    impl_->snap.connection = ConnectionState::Connected;
    impl_->snap.quality = DataQuality::Fresh;
    impl_->snap.inPosition = true;
    impl_->snap.targetHorizontalMm = 100.0;
    impl_->snap.actualHorizontalMm = 100.0;
    impl_->snap.targetVerticalMm = 100.0;
    impl_->snap.actualVerticalMm = 100.0;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success();
}

CommandResult CollimatorAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

CommandResult CollimatorAdapter::setAperture(double horizontalMm,
                                             double verticalMm,
                                             const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::NotReady, "COL600", "setAperture",
                            "COL600 未连接"),
            req.commandId);
    }
    if (horizontalMm < 0.0 || horizontalMm > 430.0 || verticalMm < 0.0 ||
        verticalMm > 430.0) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::InvalidArgument, "COL600",
                            "setAperture", "准直钨门开口超出有效范围"),
            req.commandId);
    }
    impl_->snap.targetHorizontalMm = horizontalMm;
    impl_->snap.targetVerticalMm = verticalMm;
    if (impl_->failFeedback) {
        impl_->snap.inPosition = false;
        impl_->snap.faulted = true;
        impl_->snap.lastError = ErrorInfo::make(
            ErrorCategory::HardwareFault, "COL600", "setAperture",
            "COL600 未收到叶片实际到位反馈（T07）");
        return CommandResult::failed(impl_->snap.lastError, req.commandId);
    }
    impl_->snap.actualHorizontalMm = horizontalMm;
    impl_->snap.actualVerticalMm = verticalMm;
    impl_->snap.inPosition = true;
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

CommandResult CollimatorAdapter::stop() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::failed(ErrorInfo::make(
            ErrorCategory::CapabilityUnsupported, "COL600", "stop",
            "H10 准直钨门实机未确认且未连接", 0, true));
    }
    impl_->snap.moving = false;
    return CommandResult::success();
}

CommandResult CollimatorAdapter::resetFault(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "COL600", "resetFault",
                            "H10 准直钨门实机未确认，禁止模拟复位成功", 0, true),
            req.commandId);
    }
    impl_->failFeedback = false;
    impl_->snap.faulted = false;
    impl_->snap.inPosition = true;
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

void CollimatorAdapter::injectFeedbackFailure(bool fail) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->failFeedback = fail;
}

// ===========================================================================
// FilterChangerAdapter (FILTER300)
// ===========================================================================

struct FilterChangerAdapter::Impl {
    bool realHw = false;
    bool jammed = false;
    IMotionController *motion = nullptr;
    double tgSpeedDegPerSec = 15.0;
    mutable std::mutex mutex;
    FilterSnapshot snap;

    explicit Impl(bool real) : realHw(real) {
        snap.identity = {"FILTER300", "FilterWheel", "FW-300-15Slot",
                         real ? "PLC-TG-15Slot" : "SIM-FW300-15", "1.0",
                         !real, !real};
        snap.supported = true;
        snap.slotsInfo = {
            {1,  "2.0mmSn", "Sn",  2.0, 300.00},
            {2,  "1.0mmSn", "Sn",  1.0, 285.00},
            {3,  "0.5mmSn", "Sn",  0.5, 270.00},
            {4,  "3.0mmAl", "Al",  3.0, 255.00},
            {5,  "2.0mmAl", "Al",  2.0, 240.00},
            {6,  "1.0mmAl", "Al",  1.0, 225.00},
            {7,  "2.0mmCu", "Cu",  2.0, 210.00},
            {8,  "1.0mmCu", "Cu",  1.0, 195.00},
            {9,  "0.5mmCu", "Cu",  0.5, 180.00},
            {10, "0.2mmCu", "Cu",  0.2, 165.00},
            {11, "2.0mmFe", "Fe",  2.0, 150.00},
            {12, "1.0mmFe", "Fe",  1.0, 135.00},
            {13, "0.5mmFe", "Fe",  0.5, 120.00},
            {14, "W",       "W",   0.0,  90.00},
            {15, "Air",     "Air", 0.0,  60.00}
        };
    }

    int matchSlotForAngleLocked(double angleDeg) const noexcept {
        for (const auto &s : snap.slotsInfo) {
            if (std::abs(angleDeg - s.positionDeg) <= 0.6) {
                return s.slotIndex;
            }
        }
        return 0;
    }
};

FilterChangerAdapter::FilterChangerAdapter(bool useRealHardware)
    : impl_(std::make_unique<Impl>(useRealHardware)) {}

FilterChangerAdapter::~FilterChangerAdapter() = default;

void FilterChangerAdapter::attachMotionController(IMotionController *motion,
                                                  double tgSpeedDegPerSec) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->motion = motion;
    impl_->tgSpeedDegPerSec = std::clamp(tgSpeedDegPerSec, 0.01, 20.0);
    if (motion) {
        impl_->snap.supported = true;
        impl_->snap.identity.vendor = "Beckhoff-PLC";
        impl_->snap.identity.model = "TG-FilterWheel-15Slot";
    }
}

FilterSnapshot FilterChangerAdapter::snapshot() const {
    IMotionController *mot = nullptr;
    FilterSnapshot out;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        mot = impl_->motion;
        out = impl_->snap;
    }
    if (!mot) return out;
    const auto ms = mot->snapshot();
    const auto *tg = ms.axis(AxisId::TG);
    out.identity.simulated = ms.identity.simulated;
    out.identity.hardwareConfirmed = ms.identity.hardwareConfirmed;
    out.connection = ms.connection;
    out.supported = true;
    out.updatedAt = tg ? tg->updatedAt : ms.updatedAt;
    if (ms.connection == ConnectionState::Connected && tg && tg->configured) {
        out.quality = tg->quality;
        out.busy = tg->moving;
        out.faulted = tg->faulted;
        if (tg->quality == DataQuality::Fresh) {
            std::lock_guard<std::mutex> lock(impl_->mutex);
            out.actualSlot = impl_->matchSlotForAngleLocked(tg->position);
            out.inPosition = !tg->moving && out.actualSlot > 0;
        } else {
            out.actualSlot = 0;
            out.inPosition = false;
        }
        out.lastError = tg->faulted
                            ? ErrorInfo::make(ErrorCategory::HardwareFault, "FILTER300", "TG",
                                              tg->faultCode.empty() ? "TG 滤波片轴故障" : tg->faultCode)
                            : ErrorInfo::none();
    } else {
        out.quality = DataQuality::Unknown;
        out.busy = false;
        out.inPosition = false;
        out.actualSlot = 0;
    }
    return out;
}

CommandResult FilterChangerAdapter::connect() {
    IMotionController *mot = nullptr;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        mot = impl_->motion;
        if (!mot) {
            if (impl_->realHw) {
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::CapabilityUnsupported, "FILTER300", "connect",
                    "FILTER300 未绑定 PLC TG 轴且无独立驱动协议", 0, true);
                return CommandResult::rejected(impl_->snap.lastError);
            }
            impl_->snap.connection = ConnectionState::Connected;
            impl_->snap.quality = DataQuality::Fresh;
            impl_->snap.inPosition = true;
            impl_->snap.targetSlot = 1;
            impl_->snap.actualSlot = 1;
            impl_->snap.updatedAt = SteadyClock::now();
            return CommandResult::success();
        }
    }
    return mot->snapshot().connection == ConnectionState::Connected
               ? CommandResult::success()
               : CommandResult::rejected(ErrorInfo::make(
                     ErrorCategory::NotReady, "FILTER300", "connect",
                     "请先连接运动控制 PLC（TG 轴驱动滤波片）"));
}

CommandResult FilterChangerAdapter::disconnect() {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->motion) return CommandResult::success();
    impl_->snap.connection = ConnectionState::Disconnected;
    impl_->snap.quality = DataQuality::Unknown;
    return CommandResult::success();
}

CommandResult FilterChangerAdapter::selectSlot(int slotIndex,
                                               const CommandRequest &req) {
    IMotionController *mot = nullptr;
    double targetDeg = 0.0;
    double speedDeg = 15.0;
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        bool validSlot = false;
        for (const auto &s : impl_->snap.slotsInfo) {
            if (s.slotIndex == slotIndex) {
                validSlot = true;
                targetDeg = s.positionDeg;
                break;
            }
        }
        if (!validSlot) {
            return CommandResult::rejected(
                ErrorInfo::make(ErrorCategory::InvalidArgument, "FILTER300",
                                "selectSlot", "请求的离散滤波档位不存在（需为 1–15）"),
                req.commandId);
        }
        impl_->snap.targetSlot = slotIndex;
        mot = impl_->motion;
        speedDeg = impl_->tgSpeedDegPerSec;
        if (!mot) {
            if (impl_->snap.connection != ConnectionState::Connected) {
                return CommandResult::rejected(
                    ErrorInfo::make(ErrorCategory::NotReady, "FILTER300", "selectSlot",
                                    "FILTER300 未连接"),
                    req.commandId);
            }
            if (impl_->jammed) {
                impl_->snap.inPosition = false;
                impl_->snap.faulted = true;
                impl_->snap.lastError = ErrorInfo::make(
                    ErrorCategory::HardwareFault, "FILTER300", "selectSlot",
                    "滤波片切换卡滞，未收到实际档位到位信号（T07）", 701, true);
                return CommandResult::failed(impl_->snap.lastError, req.commandId);
            }
            impl_->snap.actualSlot = slotIndex;
            impl_->snap.inPosition = true;
            impl_->snap.busy = false;
            impl_->snap.updatedAt = SteadyClock::now();
            return CommandResult::success(req.commandId);
        }
    }
    const auto cfg = mot->axisConfig(AxisId::TG);
    const double effSpeed = std::clamp(speedDeg, 0.01, std::max(0.01, cfg.maxVelocity));
    CommandRequest moveReq = req;
    moveReq.deviceId = "TG";
    const auto tgSnap = mot->snapshot();
    const auto *tg = tgSnap.axis(AxisId::TG);
    const double dist = tg ? std::abs(targetDeg - tg->position) : 420.0;
    const auto budgetMs = static_cast<std::int64_t>(std::ceil((dist / effSpeed + 10.0) * 1000.0));
    moveReq.timeout = std::chrono::milliseconds(std::max<std::int64_t>(10000, budgetMs));
    return mot->moveAbsolute(AxisId::TG, targetDeg, effSpeed, moveReq);
}

CommandResult FilterChangerAdapter::resetFault(const CommandRequest &req) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    if (impl_->realHw && impl_->snap.connection != ConnectionState::Connected) {
        return CommandResult::rejected(
            ErrorInfo::make(ErrorCategory::CapabilityUnsupported, "FILTER300", "resetFault",
                            "H11 滤波片换档机构实机未确认，禁止模拟复位成功", 0, true),
            req.commandId);
    }
    impl_->jammed = false;
    impl_->snap.faulted = false;
    impl_->snap.inPosition = true;
    impl_->snap.lastError = ErrorInfo::none();
    impl_->snap.updatedAt = SteadyClock::now();
    return CommandResult::success(req.commandId);
}

void FilterChangerAdapter::injectSlotJam(bool jammed) {
    std::lock_guard<std::mutex> lock(impl_->mutex);
    impl_->jammed = jammed;
}

} // namespace ct::acq
