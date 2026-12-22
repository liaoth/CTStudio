#include "ImageSaveService.h"
#include "Logging.h"
#include <QDir>
#include <QHash>
#include <QSet>
#include <QStorageInfo>
#include <algorithm>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#ifdef Q_OS_WIN
#include <qt_windows.h>
#endif

namespace ct::acq {
namespace {
constexpr quint64 GiB = 1ULL << 30;
constexpr quint64 MiB = 1ULL << 20;

SystemMemoryInfo readOsMemory() {
#ifdef Q_OS_WIN
    MEMORYSTATUSEX m{};
    m.dwLength = sizeof(m);
    if (GlobalMemoryStatusEx(&m)) {
        return {static_cast<quint64>(m.ullTotalPhys), static_cast<quint64>(m.ullAvailPhys)};
    }
#endif
    return {256 * GiB, 192 * GiB};
}
} // namespace
struct ImageSaveService::Impl {
    struct Job {
        quint64 bytes, seq;
        std::function<QString(QString)> work;
        bool autoCommit;
    };
    struct Lane {
        std::deque<Job> jobs;
        QString error, redirect;
        bool busy = false;
    };
    std::mutex mutex;
    std::condition_variable cv;
    MemoryReader memoryReader;
    QHash<QString, std::shared_ptr<Lane>> lanes;
    QHash<QString, std::pair<QString, quint64>> reservations;
    QHash<QString, QHash<quint64, int>> indices;
    QList<SaveRow> rows;
    QSet<int> dirty;
    bool reset = true, quit = false, discard = false;
    SaveStats stats;
    std::thread threads[2];
    quint64 availableHeadroomLocked() const {
        const SystemMemoryInfo mem = memoryReader ? memoryReader() : readOsMemory();
        const quint64 reserve = ImageSaveService::computeSystemReserveBytes(mem.totalPhys, stats.capacity);
        return mem.availPhys > reserve ? (mem.availPhys - reserve) : 0;
    }
    Impl() {
        stats.capacity = 64 * GiB;
        for (auto &t : threads)
            t = std::thread([this] { loop(); });
    }
    ~Impl() {
        {
            std::lock_guard l(mutex);
            quit = true;
        }
        cv.notify_all();
        for (auto &t : threads)
            t.join();
    }
    void change(const QString &key, quint64 seq, SavePhase phase, QString path = {}, quint64 bytes = 0,
                QString error = {}) {
        const auto idx = indices.value(key).value(seq, -1);
        if (idx < 0)
            return;
        auto &r = rows[idx];
        auto pending = [](SavePhase p) { return p != SavePhase::Saved && p != SavePhase::Incomplete; };
        if (seq && pending(r.phase)) {
            --stats.pending;
            stats.remaining -= r.bytes;
        }
        if (bytes)
            r.bytes = bytes;
        if (seq && pending(phase)) {
            ++stats.pending;
            stats.remaining += r.bytes;
        }
        if (phase == SavePhase::Saved && r.phase != phase)
            stats.written += r.bytes;
        if (!path.isEmpty())
            r.path = path;
        r.phase = phase;
        r.error = error;
        dirty.insert(idx);
    }
    void loop() {
        std::unique_lock lock(mutex);
        for (;;) {
            QString key;
            std::shared_ptr<Lane> lane;
            cv.wait(lock, [&] {
                for (auto it = lanes.begin(); it != lanes.end(); ++it) {
                    if (!it.value()->busy && it.value()->error.isEmpty() && !it.value()->jobs.empty()) {
                        key = it.key();
                        lane = it.value();
                        return true;
                    }
                }
                return quit;
            });
            if (!lane)
                return;
            lane->busy = true;
            auto &job = lane->jobs.front();
            const auto root = lane->redirect;
            if (job.autoCommit)
                change(key, job.seq, SavePhase::Writing);
            lock.unlock();
            QString error;
            try {
                error = job.work(root);
            } catch (...) {
                error = "后台保存异常";
            }
            lock.lock();
            lane->busy = false;
            if (!error.isEmpty() && !discard) {
                logging::error("acq.save_queue", "Background save failed (lane={}, seq={}): {}",
                               key.toStdString(), job.seq, error.toStdString());
                lane->error = error;
                ++stats.failures;
                bool shown = false;
                for (auto i : indices.value(key)) {
                    if (rows[i].phase == SavePhase::Saved)
                        continue;
                    change(key, rows[i].sequence, SavePhase::Failed, {}, 0, error);
                    shown = true;
                }
                // A manifest or archive failure can occur before any image exists
                // or after every image has already been committed.
                if (!shown) {
                    const int i = rows.size();
                    indices[key].insert(0, i);
                    rows.append({key, "任务提交", "归档", {}, error, 0, 0, SavePhase::Failed});
                    dirty.insert(i);
                }
            } else {
                if (job.autoCommit && error.isEmpty())
                    change(key, job.seq, SavePhase::Saved);
                stats.used -= job.bytes;
                auto done = std::move(job.work);
                lane->jobs.pop_front();
                if (lane->jobs.empty()) {
                    if (!discard && indices.value(key).contains(0))
                        change(key, 0, SavePhase::Saved);
                    lanes.remove(key);
                }
                lock.unlock();
                done = {};
                lock.lock();
            }
            cv.notify_all();
        }
    }
};
ImageSaveService::ImageSaveService(int gib) : d(std::make_unique<Impl>()) { configure(gib); }
ImageSaveService::~ImageSaveService() = default;
ImageSaveService &ImageSaveService::instance() {
    static ImageSaveService service;
    return service;
}
void ImageSaveService::configure(int gib) {
    std::lock_guard l(d->mutex);
    d->stats.capacity = std::clamp(gib, 1, 192) * GiB;
}
void ImageSaveService::setMemoryReader(MemoryReader reader) {
    std::lock_guard l(d->mutex);
    d->memoryReader = std::move(reader);
}
quint64 ImageSaveService::computeSystemReserveBytes(quint64 totalPhys, quint64 configuredCapacity) {
    // P1-1: Dynamically scale system reserve from physical RAM (20% of totalPhys, clamped to [1 GiB, 16 GiB])
    // and never reserve more than half of a small host's RAM or prevent usable headroom relative to capacity,
    // so 16/32 GiB hosts can queue frames normally while still protecting against true low-memory exhaustion.
    if (totalPhys == 0) return 1 * GiB;
    const quint64 proportional = totalPhys / 5; // 20% of physical RAM (16 GiB -> 3.2 GiB, 32 GiB -> 6.4 GiB, >=80 GiB -> 16 GiB)
    const quint64 clamped = std::clamp(proportional, 1 * GiB, 16 * GiB);
    const quint64 maxHalfHost = std::max<quint64>(512 * MiB, totalPhys / 2);
    quint64 reserve = std::min(clamped, maxHalfHost);
    // Keep reserve bounded when configured capacity is tiny on a large host? No, host OS still needs reserve;
    // configuredCapacity bounds queue growth separately via stats.capacity.
    (void)configuredCapacity;
    return reserve;
}
SaveStats ImageSaveService::stats() const {
    std::lock_guard l(d->mutex);
    auto s = d->stats;
    s.tasks = d->lanes.size();
    const quint64 headroom = d->availableHeadroomLocked();
    s.pressure = s.used >= s.capacity * 95 / 100 || headroom < 64 * MiB;
    return s;
}
bool ImageSaveService::canFit(quint64 bytes) const {
    std::lock_guard l(d->mutex);
    const quint64 headroom = d->availableHeadroomLocked();
    const bool pressure = d->stats.used >= d->stats.capacity * 95 / 100 || headroom < 64 * MiB;
    return !pressure && bytes <= d->stats.capacity - d->stats.used && bytes <= headroom;
}
bool ImageSaveService::canResume() const {
    std::lock_guard l(d->mutex);
    const quint64 headroom = d->availableHeadroomLocked();
    const bool pressure = d->stats.used >= d->stats.capacity * 95 / 100 || headroom < 64 * MiB;
    return !pressure && d->stats.used <= d->stats.capacity * 70 / 100;
}
bool ImageSaveService::submit(QString key, quint64 n, std::function<QString(QString)> work, SaveRow row,
                              bool commit, bool control) {
    std::lock_guard l(d->mutex);
    const quint64 headroom = control ? 0 : d->availableHeadroomLocked();
    if (d->discard || (control && n != 0) ||
        (!control && (n > d->stats.capacity || d->stats.used > d->stats.capacity - n ||
                      headroom < 64 * MiB || n > headroom)))
        return false;
    auto &lane = d->lanes[key];
    if (!lane)
        lane = std::make_shared<Impl::Lane>();
    if (!control && !lane->error.isEmpty())
        return false;
    if (row.sequence) {
        row.task = key;
        const int i = d->rows.size();
        d->indices[key].insert(row.sequence, i);
        d->dirty.insert(i);
        d->rows.append(row);
        ++d->stats.pending;
        d->stats.remaining += row.bytes;
    }
    d->stats.used += n;
    if (!control)
        ++d->stats.submittedSeq;
    lane->jobs.push_back({n, row.sequence, std::move(work), commit});
    d->cv.notify_one();
    return true;
}
void ImageSaveService::update(QString key, quint64 seq, SavePhase p, QString path, quint64 bytes) {
    std::lock_guard l(d->mutex);
    d->change(key, seq, p, path, bytes);
}
void ImageSaveService::incomplete(QString key, QString why) {
    std::lock_guard l(d->mutex);
    for (auto i : d->indices.value(key))
        if (d->rows[i].phase != SavePhase::Saved)
            d->change(key, d->rows[i].sequence, SavePhase::Incomplete, {}, 0, why);
}
void ImageSaveService::accountWrite(quint64 bytes) {
    std::lock_guard l(d->mutex);
    d->stats.written += bytes;
}
bool ImageSaveService::failed(QString key) const {
    std::lock_guard l(d->mutex);
    auto lane = d->lanes.value(key);
    return lane && !lane->error.isEmpty();
}
void ImageSaveService::retry(QString key, QString root) {
    std::lock_guard l(d->mutex);
    for (auto it = d->lanes.begin(); it != d->lanes.end(); ++it) {
        auto &lane = *it.value();
        if ((key.isEmpty() || key == it.key()) && !lane.error.isEmpty()) {
            if (!root.isEmpty())
                lane.redirect = root;
            lane.error.clear();
            --d->stats.failures;
            for (auto i : d->indices.value(it.key()))
                if (d->rows[i].phase == SavePhase::Failed)
                    d->change(it.key(), d->rows[i].sequence, SavePhase::Waiting);
        }
    }
    d->cv.notify_all();
}
void ImageSaveService::reserveDisk(const QString &key, const QString &root, quint64 n) {
    const auto volume = QStorageInfo(root).rootPath();
    std::lock_guard l(d->mutex);
    d->reservations.insert(key, {volume, n});
}
void ImageSaveService::releaseDisk(const QString &key) {
    std::lock_guard l(d->mutex);
    d->reservations.remove(key);
}
quint64 ImageSaveService::reserved(const QString &root) const {
    const auto volume = QStorageInfo(root).rootPath();
    quint64 n = 0;
    std::lock_guard l(d->mutex);
    for (const auto &r : d->reservations)
        if (r.first == volume)
            n += r.second;
    return n;
}
void ImageSaveService::clearSaved() {
    std::lock_guard l(d->mutex);
    d->indices.clear();
    d->dirty.clear();
    d->reset = true;
    d->rows.removeIf([](auto &r) { return r.phase == SavePhase::Saved; });
    for (int i = 0; i < d->rows.size(); ++i)
        d->indices[d->rows[i].task].insert(d->rows[i].sequence, i);
}
ImageSaveService::Changes ImageSaveService::takeChanges() {
    std::lock_guard l(d->mutex);
    Changes c;
    c.reset = d->reset;
    if (d->reset) {
        for (int i = 0; i < d->rows.size(); ++i)
            c.rows.append({i, d->rows[i]});
        d->reset = false;
    } else
        for (int i : d->dirty)
            c.rows.append({i, d->rows[i]});
    d->dirty.clear();
    return c;
}
bool ImageSaveService::discarding() const {
    std::lock_guard l(d->mutex);
    return d->discard;
}
void ImageSaveService::discardOnExit() {
    std::lock_guard l(d->mutex);
    d->discard = true;
    for (auto it = d->lanes.begin(); it != d->lanes.end();) {
        auto &lane = *it.value();
        while (lane.jobs.size() > size_t(lane.busy)) {
            d->stats.used -= lane.jobs.back().bytes;
            lane.jobs.pop_back();
        }
        if (!lane.busy)
            it = d->lanes.erase(it);
        else
            ++it;
    }
    d->stats.failures = 0;
    for (int i = 0; i < d->rows.size(); ++i) {
        const auto &r = d->rows[i];
        if (r.phase != SavePhase::Saved && r.phase != SavePhase::Incomplete)
            d->change(r.task, r.sequence, SavePhase::Incomplete, {}, 0, "退出时放弃");
    }
}
} // namespace ct::acq
