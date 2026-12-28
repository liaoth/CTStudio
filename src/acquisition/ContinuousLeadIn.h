#pragma once

#include "AreaTrajectory.h"
#include "DeviceInterfaces.h"

#include <algorithm>
#include <cmath>
#include <deque>

namespace ct::acq {

inline constexpr double continuousLeadDeg = 10.0;

struct ContinuousLeadIn {
    FreeRunningMove positioning, scan;
    static constexpr double verificationDeg = 2.0;

    static double delta(const FreeRunningMove &move, AxisId id) {
        if (id == AxisId::TR) return move.rotationDeg;
        return id == AxisId::SZ || id == AxisId::DZ ? move.liftMm : 0.0;
    }

    // The original TR and Z positions remain the origin of the projection grid.
    // Use accumulated TR coordinates, including when crossing a full revolution.
    static ContinuousLeadIn plan(const ScanRecipe &r, const MotionSnapshot &s, const IMotionController &m) {
        if (!s.axis(AxisId::TR) || !r.projectionCount || !(r.rateHz > 0 && r.scanSpanDeg > 0)) return {};
        const double speed = r.scanSpanDeg * r.rateHz / r.projectionCount;
        const double leadLift = r.trajectory.pitchMm * continuousLeadDeg / 360.0;
        const double leadRotation = r.rotationDirection * continuousLeadDeg;
        const double error = std::remainder(s.axis(AxisId::TR)->position - r.startAngleDeg, 360.0);
        const double leadTime = continuousLeadDeg / speed;
        double ramp = 0;
        for (const auto id : {AxisId::TR,AxisId::SZ,AxisId::DZ}) {
            const double v = id == AxisId::TR ? speed : std::abs(leadLift) / leadTime;
            if (!v) continue;
            const double limit = m.axisConfig(id).maxAcceleration;
            if (!(limit > 0 && std::isfinite(limit))) return {};
            ramp = std::max(ramp,v / limit);
        }
        // Allow for the initial in-position tolerance without overspeed on the return.
        const double scale = std::max(1.0,std::abs(leadRotation+error) / continuousLeadDeg);
        auto origin=FlightOrigin::capture(s);
        if (!origin) return {};
        auto entry=*origin;
        entry.tr-=leadRotation+error;
        entry.sz-=leadLift;
        entry.dz-=leadLift;
        return {{s.connectionEpoch,-leadRotation-error,-leadLift,leadTime*scale + ramp/2,ramp,origin},
                {s.connectionEpoch,r.rotationDirection*r.scanSpanDeg+leadRotation,
                 projectionLiftMm(r,r.projectionCount)+leadLift,r.projectionCount/r.rateHz+leadTime+ramp/2,ramp,entry}};
    }
};

// Check both reported velocity and the slope of successive position samples.
// Entry requires at least one verified degree before crossing the nominal start.
class ContinuousSpeedGate {
public:
    ContinuousSpeedGate(double start, double signedSpeed) : start_(start), speed_(signedSpeed) {}

    // The PLC read completes after a variable network delay. Compare the
    // accumulated position slope over a window, not the last network interval.
    bool updatePlc(const AxisState &tr) {
        using namespace std::chrono;
        if (!valid_ || !tr.moving || !std::isfinite(tr.velocity) || !std::isfinite(tr.position) ||
            !(std::abs(speed_)>0) || !std::isfinite(start_)) return valid_=false;
        const double p=(tr.position-start_)*std::copysign(1.,speed_);
        if (lastTime_ && (tr.updatedAt<=*lastTime_ || p<=previous_)) return valid_=false;
        lastTime_=tr.updatedAt;
        previous_=p;
        if (std::abs(tr.velocity/speed_-1)>0.01) {
            window_.clear();
            stableFrom_.reset();
            return valid_=p<0;
        }
        if (!stableFrom_) stableFrom_=p;
        window_.push_back({tr.updatedAt,p});
        const auto limit=tr.updatedAt-milliseconds(150);
        while (window_.size()>2 && window_[1].first<=limit) window_.pop_front();
        if (window_.front().first<=limit && window_.size()>=3) {
            const double elapsed=duration<double>(tr.updatedAt-window_.front().first).count();
            const double expected=elapsed*std::abs(speed_);
            if (!(std::abs(p-window_.front().second-expected)<=0.01*expected)) {
                window_.clear();
                stableFrom_.reset();
                return valid_=p<0;
            }
            if (p>=0 && *stableFrom_<=-1) entered_=true;
        } else if (p>=0) return valid_=false;
        return valid_=p<0 || entered_;
    }

    bool update(const AxisState &tr) {
        if (!valid_ || !tr.moving || !std::isfinite(tr.position) || !std::isfinite(tr.velocity))
            return valid_ = false;
        const double progress = (tr.position-start_) * (speed_ > 0 ? 1 : -1);
        const bool steady = std::abs(tr.velocity/speed_-1) <= 0.01;
        if (lastTime_) {
            const double dt = std::chrono::duration<double>(tr.updatedAt-*lastTime_).count();
            if (!(dt > 0 && progress > previous_)) return valid_ = false;
            const double slope = (progress-previous_) / dt;
            if (!wasSteady_ || !steady || std::abs(slope/std::abs(speed_)-1) > 0.01) {
                if (progress >= 0) return valid_ = false;
                stableFrom_.reset();
            } else if (!stableFrom_) {
                stableFrom_ = previous_;
            }
        }
        if (progress >= 0) {
            if (!stableFrom_ || *stableFrom_ > -1 || previous_ <= *stableFrom_)
                return valid_ = false;
            entered_ = true;
        }
        lastTime_ = tr.updatedAt;
        wasSteady_ = steady;
        previous_ = progress;
        return true;
    }
    bool entered() const { return valid_ && entered_; }

private:
    double start_, speed_, previous_ = 0;
    bool valid_ = true, entered_ = false, wasSteady_ = false;
    std::optional<SteadyClock::time_point> lastTime_;
    std::optional<double> stableFrom_;
    std::deque<std::pair<SteadyClock::time_point,double>> window_;
};

} // namespace ct::acq
