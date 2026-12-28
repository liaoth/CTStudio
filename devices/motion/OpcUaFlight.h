#pragma once

#include "OpcUaMotionController.h"

#include <cmath>
#include <future>
#include <set>
#include <thread>

namespace ct::acq {

inline std::string commandPrefix(int index) {
    return "MAIN.AxisControl[" + std::to_string(index) + "].";
}

// Runs entirely on the existing UA client thread. The caller is released only
// after every commanded function block has acknowledged the same start batch.
// stopAll invalidates the generation before queuing its own stop request.
namespace opcflight {
using Writes = std::vector<std::pair<std::string,double>>;
struct Channel {
    AxisId axis;
    int index;
    std::string feedback;
    double delta, start, speed;
};

inline bool permitted(const AxisState &a, double delta) {
    if (!a.configured || !a.enabled || !a.homed || a.faulted || a.quality!=DataQuality::Fresh ||
        !std::isfinite(a.position) || !std::isfinite(a.velocity)) return false;
    return delta>0 ? a.positiveDirectionAllowed.value_or(false) && !a.positiveSoftLimit.value_or(true) && !a.posHardLimit
                   : a.negativeDirectionAllowed.value_or(false) && !a.negativeSoftLimit.value_or(true) && !a.negHardLimit;
}

template<class Worker> class Flight {
    Worker &w;
    const FreeRunningMove move;
    const CommandRequest req;
    const std::uint64_t generation;
    std::promise<CommandResult> started;
    std::vector<Channel> axes;
    std::set<int> indices;
    bool armed=false, acknowledged=false, linked=false;
    bool atEndpoint(const MotionSnapshot &s, bool end) const {
        return move.origin && move.origin->matches(s,[&](AxisId id,double error) {
            return std::abs(error)<=w.configs.at(id).inPositionTolerance;
        },end?move.rotationDeg:0,end?move.liftMm:0);
    }

    CommandResult error(const char *message, ErrorCategory cat=ErrorCategory::Interlock) const {
        return CommandResult::failed(ErrorInfo::make(cat,"MOTION","FreeRunningCT",message),req.commandId);
    }
    bool canceled() const {
        return w.quitting.load() || generation!=w.cancelGeneration.load() || w.watchdogStop.load() ||
               (!acknowledged && req.isCanceled && req.isCanceled());
    }
    bool safe(const MotionSnapshot &s) const {
        if (!s.supportsFreeRunningMove || !s.controlEnabled || !s.identity.hardwareConfirmed ||
            s.connection!=ConnectionState::Connected || s.quality!=DataQuality::Fresh ||
            s.connectionEpoch!=move.connectionEpoch || !s.plcSafety.motionAllowed() ||
            s.commandStateUnknown || s.monitoringDegraded || s.reconnectPending || s.encoderTriggerArmed ||
            !s.szDzCouplingAvailable || s.szDzConfirmationRequired || s.szDzCoupled!=linked ||
            s.szDzCouplingOwned!=linked || (linked && !s.verifiedSzDzLink()) ||
            !w.valid(".Enable") || w.truth(".Enable")) return false;
        for (const auto id:kManualAxes) {
            const auto *a=s.axis(id);
            if (!a || a->quality!=DataQuality::Fresh || a->faulted) return false;
            if (id!=AxisId::TR && !(move.liftMm && (id==AxisId::SZ || id==AxisId::DZ)) &&
                !a->stopConfirmed) return false;
        }
        for (auto id:{AxisId::TX,AxisId::SZ,AxisId::DZ}) {
            if (move.liftMm && id!=AxisId::TX) continue;
            const auto &a=*s.axis(id);
            const double start=id==AxisId::TX ? move.origin->tx :
                               id==AxisId::SZ ? move.origin->sz : move.origin->dz;
            if (!a.homed || !a.enabled || !(std::abs(a.position-start)<=w.configs.at(id).inPositionTolerance))
                return false;
        }
        if (linked) {
            const auto &dz=*s.axis(AxisId::DZ);
            const auto &sz=*s.axis(AxisId::SZ);
            if (!(std::abs(dz.position-sz.position-w.coupledOffset)<=0.25) ||
                (move.liftMm && !permitted(dz,move.liftMm))) return false;
        }
        return true;
    }
    bool ready(const MotionSnapshot &s) const {
        if (!atEndpoint(s,false) || !safe(s) || !s.allAxesStopped() || !w.ownedCommands.empty()) return false;
        for (const auto &a:axes) {
            const auto &state=*s.axis(a.axis);
            if (!permitted(state,a.delta) || !state.stopConfirmed ||
                std::abs(state.position-a.start)>w.configs.at(a.axis).inPositionTolerance ||
                !w.check(a.axis,a.start+a.delta,a.speed).ok()) return false;
            for (const auto *bit:{"Busy","Active","Done","Error"})
                if (!w.valid(a.feedback+bit) || w.truth(a.feedback+bit)) return false;
        }
        for (int index:{5,6,7,10})
            for (const auto *bit:{"Jog_F","Jog_R","IncPosStart","AbsPosStart","Axis_stop"}) {
                const auto key=commandPrefix(index)+bit;
                if (!w.valid(key) || w.truth(key)) return false;
            }
        return true;
    }
    CommandResult execute() {
        using namespace std::chrono;
        if (canceled()) return CommandResult::canceled("MOTION","FreeRunningCT",req.commandId);
        if (!req.lease.valid() || !req.lease.allowMotion || req.runId.empty() ||
            req.lease.ownerId!=req.runId || req.lease.pair!=PairId::P300_AREA ||
            !w.options.controlEnabled || !w.options.trFullRotationEnabled)
            return error("Continuous motion requires a scan lease and confirmed full TR travel.",ErrorCategory::PermissionDenied);
        const double cruise=move.equivalentCruiseSec();
        if (!move.connectionEpoch || !(move.durationSec>0 && std::isfinite(move.durationSec)) ||
            !(move.rampSec>0 && move.rampSec<=move.durationSec) || !std::isfinite(move.liftMm) ||
            !(std::abs(move.rotationDeg)>0 && std::abs(move.rotationDeg)<=36010.01))
            return error("Invalid bounded motion.",ErrorCategory::InvalidArgument);
        if (!w.poll(true) || w.consecutiveReadFailures) return error("No fresh motion feedback.");
        const auto before=w.snapshot();
        if (!atEndpoint(before,false)) return error("Planned start position or linkage changed.");
        linked=before.verifiedSzDzLink();
        axes.push_back({AxisId::TR,7,"MAIN.amc_Pc_AxisControlR1.AX_MoveRelative.",move.rotationDeg,
                        before.axis(AxisId::TR)->position,std::abs(move.rotationDeg)/cruise});
        if (move.liftMm) {
            if (!linked || std::abs(move.liftMm)/cruise>w.configs.at(AxisId::DZ).maxVelocity)
                return error("Helical motion requires confirmed SZ/DZ gearing and speed.");
            axes.push_back({AxisId::SZ,10,"MAIN.amc_Pc_GearAxisControl.AX_MoveRelative.",move.liftMm,
                            before.axis(AxisId::SZ)->position,std::abs(move.liftMm)/cruise});
        }
        if (!ready(before)) return error("Motion authority, command channels or travel invalid.");
        Writes parameters,edges;
        for (const auto &a:axes) {
            if (!(a.speed<=w.configs.at(a.axis).maxAcceleration*move.rampSec+1e-8))
                return error("Acceleration limit exceeded.");
            const auto prefix=commandPrefix(a.index);
            parameters.emplace_back(prefix+"PosSpeed",a.speed);
            parameters.emplace_back(prefix+"Incpos",a.delta);
            edges.emplace_back(prefix+"IncPosStart",1);
            indices.insert(a.index);
        }
        if (canceled()) return CommandResult::canceled("MOTION","FreeRunningCT",req.commandId);
        if (auto rc=w.write(parameters); !rc.ok()) return rc;
        if (!w.poll(true) || w.consecutiveReadFailures || !ready(w.snapshot())) return error("Motion gate changed before start.");
        if (canceled()) return CommandResult::canceled("MOTION","FreeRunningCT",req.commandId);
        w.ownedCommands=indices;
        w.activity.store(true);
        armed=true;
        const auto begin=SteadyClock::now();
        if (auto rc=w.write(edges); !rc.ok()) return rc;
        for (;;) {
            if (canceled()) return CommandResult::canceled("MOTION","FreeRunningCT",req.commandId);
            if (!w.poll(true) || w.consecutiveReadFailures)
                return error("Lost PLC motion feedback.",ErrorCategory::Transport);
            const auto s=w.snapshot();
            if (!safe(s)) return error("Motion interlock, gearing or PLC session changed.");
            bool active=true, complete=true, partial=false;
            for (const auto &a:axes) {
                const auto &state=*s.axis(a.axis);
                for (const auto *bit:{"Busy","Active","Done","Error"})
                    if (!w.valid(a.feedback+bit)) return error("Invalid motion block feedback.");
                if (!permitted(state,a.delta) || w.truth(a.feedback+"Error") ||
                    !w.truth(commandPrefix(a.index)+"IncPosStart") ||
                    (state.position-a.start)*std::copysign(1.0,a.delta)<-0.02 ||
                    std::abs(state.position-a.start)>std::abs(a.delta)+0.02)
                    return error("Unexpected motion, limit or function block error.");
                const bool moving=(w.truth(a.feedback+"Busy") || w.truth(a.feedback+"Active")) && state.moving;
                const bool done=w.truth(a.feedback+"Done") && state.stopConfirmed &&
                    std::abs(state.position-a.start-a.delta)<=w.configs.at(a.axis).inPositionTolerance;
                if (acknowledged && !moving && !done) return error("Axis stopped before target.");
                partial=partial || moving;
                active=active && moving;
                complete=complete && done;
            }
            if (partial && !active && !acknowledged && SteadyClock::now()-begin>milliseconds(150))
                return error("Incomplete linked motion start.");
            if (!acknowledged && active) {
                if (canceled()) return CommandResult::canceled("MOTION","FreeRunningCT",req.commandId);
                { std::lock_guard lock(w.snapshotMutex); w.snap.trajectoryActive=true; w.snap.lastError={}; }
                acknowledged=true;
                started.set_value(CommandResult::success(req.commandId));
            }
            // The Z2 follower may report standstill one PLC cycle after the group.
            if (complete && (!move.liftMm || s.axis(AxisId::DZ)->stopConfirmed)) {
                if (!acknowledged || !atEndpoint(s,true))
                    return error("Trajectory did not confirm simultaneous motion or follower stop.");
                for (auto &edge:edges) edge.second=0;
                if (auto rc=w.write(edges); !rc.ok()) return rc;
                if (!w.poll(true) || w.consecutiveReadFailures) return error("Lost final position confirmation.");
                const auto finalState=w.snapshot();
                // trajectoryActive remains set until run() publishes the outcome.
                if (!safe(finalState) || !atEndpoint(finalState,true))
                    return error("Final position changed after clearing start.");
                for (const auto id:kManualAxes)
                    if (!finalState.axis(id)->stopConfirmed) return error("Standstill not confirmed.");
                for (const auto &a:axes) {
                    const auto key=commandPrefix(a.index)+"IncPosStart";
                    if (!w.valid(key) || w.truth(key)) return error("Start bit failed to clear.");
                }
                w.ownedCommands.clear();
                w.activity.store(false);
                return CommandResult::success(req.commandId);
            }
            const auto elapsed=SteadyClock::now()-begin;
            if ((!acknowledged && elapsed>seconds(2)) || elapsed>duration<double>(move.durationSec+3))
                return error("Continuous motion timeout.",ErrorCategory::Timeout);
            std::this_thread::sleep_for(milliseconds(5));
        }
    }
    void run() {
        CommandResult result;
        try { result=execute(); }
        catch (...) { result=error("Continuous motion worker failed.",ErrorCategory::Unknown); }
        if (!result.ok() && armed && w.connected) {
            // Publish the failure before waiting for MC_Stop so beam shutdown
            // on the acquisition thread need not wait for axis standstill.
            w.record(result.error);
            const auto stop=w.stop(indices);
            if (!stop.ok()) result=stop;
        }
        {
            std::lock_guard lock(w.snapshotMutex);
            if (armed) w.snap.trajectoryActive=false;
            if (!result.ok()) w.snap.lastError=result.error;
        }
        if (!acknowledged) started.set_value(result);
    }
public:
    Flight(Worker &worker, FreeRunningMove m, CommandRequest r)
        : w(worker),move(m),req(std::move(r)),generation(w.cancelGeneration.load()) {}
    static CommandResult start(Worker &worker, const FreeRunningMove &move, const CommandRequest &req) {
        auto task=std::make_shared<Flight>(worker,move,req);
        auto result=task->started.get_future();
        {
            std::lock_guard lock(worker.queueMutex);
            if (worker.quitting.load() || worker.activity.load() || !worker.queue.empty())
                return task->error("Motion controller busy.",ErrorCategory::Busy);
            worker.queue.emplace_back([task]{ task->run(); });
        }
        worker.wake.notify_all();
        return result.get();
    }
};
} // namespace opcflight
} // namespace ct::acq
