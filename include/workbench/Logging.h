#pragma once
#include "Export.h"

// Process-wide logging facade backed by spdlog.
//
// The facade keeps spdlog out of the public headers: application code uses
// plain strings or std::format, and UI sinks register a callback. Logging is
// safe to call from any thread; sink callbacks must marshal to their own
// thread if they touch widgets.

#include <cstddef>
#include <filesystem>
#include <format>
#include <functional>
#include <string>
#include <string_view>
#include <utility>

namespace workbench::logging {

enum class Level { Trace = 0, Debug, Info, Warn, Error, Critical };

struct Entry {
    Level level = Level::Info;
    std::string timestamp;
    std::string category;
    std::string message;
};

using Sink = std::function<void(const Entry&)>;

// Creates the rotating file sink (<directory>/<applicationName>.log), an
// optional console sink and the callback dispatcher. Calling it more than once
// is a no-op.
WORKBENCH_CORE_API void initialize(const std::filesystem::path& directory,
                std::string applicationName,
                bool console = true);
WORKBENCH_CORE_API std::size_t pruneOldFiles(const std::filesystem::path &directory,
                          std::string_view applicationName, int retentionDays);

WORKBENCH_CORE_API void shutdown();

// Registers a callback sink. Recent entries are replayed so a log panel created
// after startup still shows the initial messages. Returns an id for removeSink.
WORKBENCH_CORE_API std::size_t addSink(Sink sink);
WORKBENCH_CORE_API void removeSink(std::size_t id);

WORKBENCH_CORE_API void log(Level level, std::string_view category, std::string_view message);

WORKBENCH_CORE_API const std::filesystem::path& logFilePath();
WORKBENCH_CORE_API const char *levelName(Level level);

template <typename... Args>
void trace(std::string_view category, std::format_string<Args...> text,
           Args &&...args) {
    log(Level::Trace, category, std::format(text, std::forward<Args>(args)...));
}

template <typename... Args>
void debug(std::string_view category, std::format_string<Args...> text,
           Args &&...args) {
    log(Level::Debug, category, std::format(text, std::forward<Args>(args)...));
}

template <typename... Args>
void info(std::string_view category, std::format_string<Args...> text,
          Args &&...args) {
    log(Level::Info, category, std::format(text, std::forward<Args>(args)...));
}

template <typename... Args>
void warn(std::string_view category, std::format_string<Args...> text,
          Args &&...args) {
    log(Level::Warn, category, std::format(text, std::forward<Args>(args)...));
}

template <typename... Args>
void error(std::string_view category, std::format_string<Args...> text,
           Args &&...args) {
    log(Level::Error, category, std::format(text, std::forward<Args>(args)...));
}

template <typename... Args>
void critical(std::string_view category, std::format_string<Args...> text,
              Args &&...args) {
    log(Level::Critical, category,
        std::format(text, std::forward<Args>(args)...));
}

} // namespace workbench::logging
