#include <workbench/Logging.h>

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace workbench::logging {
namespace {

struct SinkRecord {
    std::size_t id = 0;
    Sink fn;
    std::recursive_mutex callMutex;
    std::atomic<bool> active{true};
    std::uint64_t replayedMaxSeq = 0;
    std::size_t inFlightCount = 0; // guarded by g_mutex
};

struct SequencedEntry {
    std::uint64_t seq = 0;
    Entry entry;
};

std::mutex g_mutex;
std::condition_variable g_drainCv;
std::shared_ptr<spdlog::logger> g_logger;
std::map<std::size_t, std::shared_ptr<SinkRecord>> g_sinks;
std::map<std::size_t, std::shared_ptr<SinkRecord>> g_drainingSinks;
std::size_t g_nextSink = 1;
std::uint64_t g_nextSeq = 1;
std::vector<SequencedEntry> g_history;
std::filesystem::path g_logFile;
std::once_flag g_once;

thread_local std::vector<std::size_t> t_activeSinkStack;

struct ActiveSinkScope {
    explicit ActiveSinkScope(std::size_t id) : id_(id) {
        t_activeSinkStack.push_back(id_);
    }
    ~ActiveSinkScope() {
        if (!t_activeSinkStack.empty() && t_activeSinkStack.back() == id_) {
            t_activeSinkStack.pop_back();
        }
    }
    std::size_t id_;
};

void releaseSinkPending(const std::shared_ptr<SinkRecord> &rec) {
    if (!rec) return;
    bool notify = false;
    {
        std::lock_guard lock(g_mutex);
        if (rec->inFlightCount > 0) --rec->inFlightCount;
        if (rec->inFlightCount == 0) {
            if (!rec->active.load(std::memory_order_acquire)) {
                auto dit = g_drainingSinks.find(rec->id);
                if (dit != g_drainingSinks.end() && dit->second == rec) {
                    g_drainingSinks.erase(dit);
                }
            }
            notify = true;
        }
    }
    if (notify) {
        g_drainCv.notify_all();
    }
}

spdlog::level::level_enum toSpdlog(Level level) {
    switch (level) {
    case Level::Trace: return spdlog::level::trace;
    case Level::Debug: return spdlog::level::debug;
    case Level::Info: return spdlog::level::info;
    case Level::Warn: return spdlog::level::warn;
    case Level::Error: return spdlog::level::err;
    case Level::Critical: return spdlog::level::critical;
    }
    return spdlog::level::info;
}

Level fromSpdlog(spdlog::level::level_enum level) {
    switch (level) {
    case spdlog::level::trace: return Level::Trace;
    case spdlog::level::debug: return Level::Debug;
    case spdlog::level::info: return Level::Info;
    case spdlog::level::warn: return Level::Warn;
    case spdlog::level::err: return Level::Error;
    case spdlog::level::critical: return Level::Critical;
    default: return Level::Info;
    }
}

std::string formatTimestamp(const spdlog::log_clock::time_point &point) {
    const auto sinceEpoch = point.time_since_epoch();
    const auto seconds =
        std::chrono::duration_cast<std::chrono::seconds>(sinceEpoch);
    const auto millis =
        std::chrono::duration_cast<std::chrono::milliseconds>(sinceEpoch -
                                                              seconds)
            .count();
    const std::time_t value = std::chrono::system_clock::to_time_t(
        std::chrono::system_clock::time_point(seconds));
    std::tm local{};
#if defined(_WIN32)
    localtime_s(&local, &value);
#else
    localtime_r(&value, &local);
#endif
    char buffer[40]{};
    std::snprintf(buffer, sizeof(buffer),
                  "%04d-%02d-%02d %02d:%02d:%02d.%03lld",
                  local.tm_year + 1900, local.tm_mon + 1, local.tm_mday,
                  local.tm_hour, local.tm_min, local.tm_sec,
                  static_cast<long long>(millis));
    return buffer;
}

// Splits the "[category] message" payload used by log() back into its parts.
void splitPayload(const std::string &payload, std::string *category,
                  std::string *message) {
    if (payload.size() > 3 && payload.front() == '[') {
        const auto end = payload.find("] ");
        if (end != std::string::npos && end > 1) {
            *category = payload.substr(1, end - 1);
            *message = payload.substr(end + 2);
            return;
        }
    }
    *category = "app";
    *message = payload;
}

class CallbackSink final : public spdlog::sinks::sink {
public:
    void log(const spdlog::details::log_msg &msg) override {
        if (!should_log(msg.level)) return;
        Entry entry;
        entry.level = fromSpdlog(msg.level);
        entry.timestamp = formatTimestamp(msg.time);
        splitPayload(std::string(msg.payload.data(), msg.payload.size()),
                     &entry.category, &entry.message);

        std::vector<std::shared_ptr<SinkRecord>> sinks;
        std::uint64_t seq = 0;
        {
            std::lock_guard lock(g_mutex);
            seq = g_nextSeq++;
            sinks.reserve(g_sinks.size());
            for (const auto &item : g_sinks) {
                if (item.second && item.second->active.load(std::memory_order_acquire)) {
                    ++item.second->inFlightCount;
                    sinks.push_back(item.second);
                }
            }
            g_history.push_back({seq, entry});
            if (g_history.size() > 600) {
                g_history.erase(g_history.begin());
            }
        }
        for (const auto &rec : sinks) {
            if (!rec) continue;
            struct PendingGuard {
                std::shared_ptr<SinkRecord> rec;
                ~PendingGuard() { releaseSinkPending(rec); }
            } pendingGuard{rec};

            std::lock_guard callLock(rec->callMutex);
            if (!rec->active.load(std::memory_order_acquire) || seq <= rec->replayedMaxSeq) {
                continue;
            }
            ActiveSinkScope scope(rec->id);
            try {
                rec->fn(entry);
            } catch (...) {
                // A broken UI sink must never take down the logger.
            }
        }
    }

    void flush() override {}
    void set_pattern(const std::string &) override {}
    void set_formatter(std::unique_ptr<spdlog::formatter>) override {}
};

} // namespace

std::size_t pruneOldFiles(const std::filesystem::path &directory,
                          std::string_view applicationName, int retentionDays) {
    if (retentionDays <= 0) return 0;
    std::error_code error;
    if (!std::filesystem::is_directory(directory, error)) return 0;
    const auto cutoff = std::filesystem::file_time_type::clock::now() -
                        std::chrono::hours(24 * retentionDays);
    const std::string prefix = std::string(applicationName) + ".log";
    std::size_t removed = 0;
    for (std::filesystem::directory_iterator it(directory, error), end;
         !error && it != end; it.increment(error)) {
        if (!it->is_regular_file(error)) continue;
        const auto u8Name = it->path().filename().u8string();
        const std::string name(reinterpret_cast<const char *>(u8Name.data()), u8Name.size());
        if (name != prefix && !name.starts_with(prefix + ".")) continue;
        if (it->last_write_time(error) < cutoff && !error &&
            std::filesystem::remove(it->path(), error) && !error) ++removed;
        error.clear();
    }
    return removed;
}

void initialize(const std::filesystem::path &directory,
                std::string applicationName, bool console) {
    std::call_once(g_once, [&] {
        std::error_code error;
        if (!directory.empty()) {
            std::filesystem::create_directories(directory, error);
        }
        const auto base = directory.empty()
                              ? std::filesystem::path(applicationName)
                              : directory / (applicationName + ".log");
        {
            std::lock_guard lock(g_mutex);
            g_logFile = base;
        }

        std::vector<spdlog::sink_ptr> sinks;
        if (!directory.empty()) {
            try {
#if defined(_WIN32)
    #if !defined(SPDLOG_WCHAR_FILENAMES)
    #error Windows file logging requires a consistently built wide-filename spdlog
    #endif
                sinks.push_back(
                    std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                        base.wstring(), 5 * 1024 * 1024, 3));
#else
                const auto u8 = base.u8string();
                const std::string utf8Path(reinterpret_cast<const char *>(u8.data()), u8.size());
                sinks.push_back(
                    std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                        utf8Path, 5 * 1024 * 1024, 3));
#endif
            } catch (const std::exception &exception) {
                std::fprintf(stderr, "workbench::logging: file sink unavailable: %s\n",
                            exception.what());
            }
        }
        if (console) {
            sinks.push_back(
                std::make_shared<spdlog::sinks::stdout_color_sink_mt>());
        }
        sinks.push_back(std::make_shared<CallbackSink>());

        auto logger = std::make_shared<spdlog::logger>(
            applicationName, sinks.begin(), sinks.end());
        logger->set_level(spdlog::level::trace);
        logger->set_pattern("%Y-%m-%d %H:%M:%S.%e [%l] [%n] %v");
        logger->flush_on(spdlog::level::warn);
        spdlog::register_logger(logger);
        {
            std::lock_guard lock(g_mutex);
            g_logger = logger;
        }
    });
}

void shutdown() {
    std::shared_ptr<spdlog::logger> logger;
    {
        std::lock_guard lock(g_mutex);
        logger = g_logger;
        g_logger.reset();
    }
    if (logger) {
        logger->flush();
    }
    spdlog::shutdown();
}

std::size_t addSink(Sink sink) {
    if (!sink) {
        return 0;
    }
    auto rec = std::make_shared<SinkRecord>();
    rec->fn = std::move(sink);

    // Hold rec->callMutex during registration + history replay so concurrent log()
    // calls on other threads strictly follow replayed history in order with zero duplicates!
    std::lock_guard callLock(rec->callMutex);
    std::vector<SequencedEntry> history;
    std::size_t id = 0;
    {
        std::lock_guard lock(g_mutex);
        id = g_nextSink++;
        rec->id = id;
        history = g_history;
        rec->replayedMaxSeq = history.empty() ? 0 : history.back().seq;
        rec->inFlightCount = 1;
        g_sinks.emplace(id, rec);
    }
    struct ReplayRelease {
        std::shared_ptr<SinkRecord> rec;
        ~ReplayRelease() { releaseSinkPending(rec); }
    } replayRelease{rec};
    ActiveSinkScope replayScope(id);
    for (const auto &item : history) {
        if (!rec->active.load(std::memory_order_acquire)) break;
        try {
            rec->fn(item.entry);
        } catch (...) {
        }
    }
    return id;
}

void removeSink(std::size_t id) {
    if (id == 0) {
        return;
    }
    std::shared_ptr<SinkRecord> droppedIdle;
    std::unique_lock lock(g_mutex);
    std::shared_ptr<SinkRecord> target;
    auto it = g_sinks.find(id);
    if (it != g_sinks.end()) {
        auto removed = std::move(it->second);
        g_sinks.erase(it);
        removed->active.store(false, std::memory_order_release);
        if (removed->inFlightCount > 0) {
            g_drainingSinks[id] = removed;
            target = std::move(removed);
        } else {
            droppedIdle = std::move(removed);
        }
    } else {
        auto dit = g_drainingSinks.find(id);
        if (dit != g_drainingSinks.end()) {
            target = dit->second;
        }
    }
    // Wait for in-flight sink callbacks ONLY from non-callback threads so dual-sink
    // cross-thread self/mutual removal can never enter an AB-BA wait cycle!
    if (target && t_activeSinkStack.empty()) {
        g_drainCv.wait(lock, [&target]() { return target->inFlightCount == 0; });
    }
    lock.unlock();
    droppedIdle.reset();
}

void log(Level level, std::string_view category, std::string_view message) {
    std::shared_ptr<spdlog::logger> logger;
    {
        std::lock_guard lock(g_mutex);
        logger = g_logger;
    }
    const std::string full =
        "[" + std::string(category) + "] " + std::string(message);
    if (logger) {
        logger->log(toSpdlog(level), full);
        return;
    }
    std::fprintf(stderr, "[%s] %s\n", levelName(level), full.c_str());
}

const std::filesystem::path &logFilePath() {
    std::lock_guard lock(g_mutex);
    return g_logFile;
}

const char *levelName(Level level) {
    switch (level) {
    case Level::Trace: return "TRACE";
    case Level::Debug: return "DEBUG";
    case Level::Info: return "INFO";
    case Level::Warn: return "WARN";
    case Level::Error: return "ERROR";
    case Level::Critical: return "CRITICAL";
    }
    return "INFO";
}

} // namespace workbench::logging
