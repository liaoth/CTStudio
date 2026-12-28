#pragma once

#include "processing/helical/HelicalTypes.h"
#include <QLockFile>
#include <atomic>

namespace ct::recon {

// Worker-thread only. The online owner advertises demand before waiting for
// compute. Offline code may release only between independent units of work.
class ReconComputeLease final {
public:
    static QString defaultRoot();
    explicit ReconComputeLease(bool online, const QString &root = defaultRoot());
    static bool onlinePending(const QString &root = defaultRoot());
    bool acquire(const std::atomic_bool *cancel, const std::function<void(bool)> &onWait = {});
    // The caller owns this lease and the cancel flag until the synchronous export returns.
    helical::SlabGate offlineGate(const std::atomic_bool *cancel, std::function<void(bool)> onWait = {});
    void release();
private:
    const bool online_;
    const QString root_;
    QLockFile intent_, compute_;
};

} // namespace ct::recon
