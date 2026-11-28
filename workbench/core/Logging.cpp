#include <workbench/Logging.h>

#include <spdlog/sinks/rotating_file_sink.h>
#include <spdlog/sinks/sink.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/spdlog.h>

#include <chrono>
#include <cstdio>
#include <ctime>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

namespace workbench::logging {
namespace {

std::mutex g_mutex;
std::shared_ptr<spdlog::logger> g_logger;
std::map<std::size_t, Sink> g_sinks;
std::size_t g_nextSink = 1;
std::vector<Entry> g_history;
std::filesystem::path g_logFile;
std::once_flag g_once;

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

        std::vector<Sink> sinks;
        {
            std::lock_guard lock(g_mutex);
            sinks.reserve(g_sinks.size());
            for (const auto &item : g_sinks) {
                sinks.push_back(item.second);
            }
            g_history.push_back(entry);
            if (g_history.size() > 600) {
                g_history.erase(g_history.begin());
            }
        }
        for (const auto &sink : sinks) {
            try {
                sink(entry);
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
        const std::string name = it->path().filename().string();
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
        g_logFile = base;

        std::vector<spdlog::sink_ptr> sinks;
        if (!directory.empty()) {
            try {
                sinks.push_back(
                    std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
                        g_logFile.string(), 5 * 1024 * 1024, 3));
            } catch (const std::exception &exception) {
                std::fprintf(stderr, "ct::logging: file sink unavailable: %s\n",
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
    std::vector<Entry> history;
    std::size_t id = 0;
    {
        std::lock_guard lock(g_mutex);
        id = g_nextSink++;
        g_sinks.emplace(id, std::move(sink));
        history = g_history;
    }
    const auto callback = [id](const Entry &entry) {
        Sink copy;
        {
            std::lock_guard lock(g_mutex);
            const auto found = g_sinks.find(id);
            if (found == g_sinks.end()) {
                return;
            }
            copy = found->second;
        }
        try {
            copy(entry);
        } catch (...) {
        }
    };
    for (const auto &entry : history) {
        callback(entry);
    }
    return id;
}

void removeSink(std::size_t id) {
    if (id == 0) {
        return;
    }
    std::lock_guard lock(g_mutex);
    g_sinks.erase(id);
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

const std::filesystem::path &logFilePath() { return g_logFile; }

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
