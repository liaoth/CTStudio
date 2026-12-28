#include "ReconComputeLease.h"
#include "Logging.h"
#include <QDir>
#include <QThread>

namespace ct::recon {
namespace {
QString marker(const QString &root) { return root+"/online.lock"; }
}

QString ReconComputeLease::defaultRoot() {
    return QDir::tempPath()+"/CTStudio-Reconstruction";
}

ReconComputeLease::ReconComputeLease(bool online,const QString &root)
    : online_(online),root_(root),intent_(marker(root)),compute_(root+"/compute.lock") {
    intent_.setStaleLockTime(0);
    compute_.setStaleLockTime(0);
}

bool ReconComputeLease::onlinePending(const QString &root) {
    if (!QFileInfo::exists(marker(root))) return false;
    // A crashed owner must not keep the offline queue parked forever.
    QLockFile probe(marker(root));
    probe.setStaleLockTime(0);
    return !probe.tryLock(0) && probe.error()==QLockFile::LockFailedError;
}

void ReconComputeLease::release() {
    if (compute_.isLocked()) compute_.unlock();
    if (intent_.isLocked()) intent_.unlock();
}

helical::SlabGate ReconComputeLease::offlineGate(const std::atomic_bool *cancel, std::function<void(bool)> onWait) {
    if (online_) return {};
    return {[root=root_] { return onlinePending(root); },
            [this,cancel,onWait] { return acquire(cancel,onWait); }};
}

bool ReconComputeLease::acquire(const std::atomic_bool *cancel, const std::function<void(bool)> &onWait) {
    const auto canceled=[&] {return cancel && cancel->load();};
    const auto fail=[&] {
        release();
        if (!canceled()) logging::warn("recon.scheduler","Compute lock unavailable online={}",online_);
        return false;
    };
    if (canceled() || !QDir().mkpath(root_)) return fail();
    if (compute_.isLocked()) {
        if (online_ || !onlinePending(root_)) return true;
        release();
    }
    bool waited=false;
    while (!canceled()) {
        if (online_ && !intent_.isLocked() && !intent_.tryLock(0) &&
            intent_.error()!=QLockFile::LockFailedError) return fail();
        if (online_ ? intent_.isLocked() : !onlinePending(root_)) {
            if (compute_.tryLock(0)) {
                if (canceled()) return fail();
                // An online request can arrive between the initial check and acquisition.
                if (online_ || !onlinePending(root_)) {
                    if (waited) {
                        logging::info("recon.scheduler","Compute resumed online={}",online_);
                        if (onWait) onWait(false);
                    }
                    return true;
                }
                compute_.unlock();
            } else if (compute_.error()!=QLockFile::LockFailedError) return fail();
        }
        if (!waited) {
            logging::info("recon.scheduler","Waiting for compute online={}",online_);
            if (onWait) onWait(true);
        }
        waited=true;
        QThread::msleep(50);
    }
    return fail();
}

} // namespace ct::recon
