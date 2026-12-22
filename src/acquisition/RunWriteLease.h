#pragma once

#include <QFileInfo>
#include <filesystem>
#include <mutex>
#include <set>

namespace ct::acq::detail {

// A live manifest belongs to its writer, including independent AEOS passes.
// No on-disk marker survives a crash. Run directories are never reused.
class RunWriteLease final {
public:
    explicit RunWriteLease(const std::filesystem::path &directory) : key_(key(directory)) {
        std::lock_guard lock(mutex_);
        live_.insert(key_);
    }
    ~RunWriteLease() {
        std::lock_guard lock(mutex_);
        live_.erase(live_.find(key_));
    }
    RunWriteLease(const RunWriteLease &) = delete;
    RunWriteLease &operator=(const RunWriteLease &) = delete;

    static bool isLive(const std::filesystem::path &directory) {
        const auto path = key(directory);
        std::lock_guard lock(mutex_);
        return live_.contains(path);
    }

private:
    static QString key(const std::filesystem::path &directory) {
        const QFileInfo info(QString::fromStdWString(directory.wstring()));
        auto path = info.canonicalFilePath();
        if (path.isEmpty()) path = info.absoluteFilePath();
#ifdef Q_OS_WIN
        path = path.toCaseFolded();
#endif
        return path;
    }
    QString key_;
    inline static std::mutex mutex_;
    inline static std::multiset<QString> live_;
};

} // namespace ct::acq::detail
