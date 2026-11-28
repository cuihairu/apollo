#pragma once

#include "apollo/core/log/logger.hpp"
#include "apollo/core/log/log_level.h"
#include "apollo/core/log/appender.h"
#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/console_appender.h"
#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <mutex>
#include <vector>

namespace apollo {
namespace core {
namespace log {

// Compatibility alias (P0-6 dual-tree convergence): the legacy in-memory
// LogLevel had Warn, the live tree uses Warning
inline constexpr LogLevel Warn = LogLevel::Warning;

// Legacy in-memory API surface (folded in by P0-6): the to_string free
// function (log_level.h provides the camelCase toString; this adds the
// snake_case spelling)
inline std::string_view to_string(LogLevel level) {
    return toString(level);
}

struct LogEntry {
    LogLevel level = LogLevel::Info;
    std::string category;
    std::string message;
};

struct LogManagerConfig {
    std::string defaultLoggerName = "root";
    LogLevel defaultLevel = LogLevel::Info;

    bool consoleEnabled = true;
    ConsoleAppenderConfig consoleConfig;

    bool fileEnabled = false;
    FileAppenderConfig fileConfig;

    /// Process identity (§5.1 structured line proc= key, injected once at
    /// startup; empty = not set)
    std::string processIdentity;

    /// Push outlet (L4: second outlet of logging.md §5's dual-outlet design).
    /// Non-empty = attach a PushAppender to the default logger, called once
    /// per structured line; the transport adapter (link client) is injected,
    /// and disconnected-degradation terms belong to the adapter. Empty = off
    /// (v1 terms). Effective on the builtin branch only (spdlog branch not
    /// wired, no spdlog in this environment).
    std::function<void(const std::string&)> pushSink;

    static LogManagerConfig createDefault() {
        return LogManagerConfig{};
    }

    static LogManagerConfig createConsoleOnly(LogLevel level = LogLevel::Info) {
        LogManagerConfig cfg;
        cfg.defaultLevel = level;
        cfg.consoleEnabled = true;
        cfg.fileEnabled = false;
        return cfg;
    }

    static LogManagerConfig createFileOnly(
        const std::string& filePath,
        LogLevel level = LogLevel::Info)
    {
        LogManagerConfig cfg;
        cfg.defaultLevel = level;
        cfg.consoleEnabled = false;
        cfg.fileEnabled = true;
        cfg.fileConfig.baseName = filePath;
        return cfg;
    }

    static LogManagerConfig createCombined(
        const std::string& filePath,
        LogLevel level = LogLevel::Info)
    {
        LogManagerConfig cfg;
        cfg.defaultLevel = level;
        cfg.consoleEnabled = true;
        cfg.fileEnabled = true;
        cfg.fileConfig.baseName = filePath;
        return cfg;
    }
};

class LogManager {
public:
    static LogManager& instance();

    LogManager(const LogManager&) = delete;
    LogManager& operator=(const LogManager&) = delete;
    LogManager(LogManager&&) = delete;
    LogManager& operator=(LogManager&&) = delete;

    void initialize(const LogManagerConfig& config = LogManagerConfig::createDefault());
    void shutdown();

    LoggerPtr getDefaultLogger();
    LoggerPtr getLogger(const std::string& name);
    LoggerPtr createLogger(const std::string& name, LogLevel level = LogLevel::All);
    void removeLogger(const std::string& name);

    bool hasLogger(const std::string& name) const;
    std::vector<std::string> getLoggerNames() const;

    void setDefaultLevel(LogLevel level);
    LogLevel getDefaultLevel() const { return defaultLevel_; }

    void flushAll();
    void write(LogLevel level, std::string logger, std::string message);

    // ---- Convergence surface (P0-6): four legacy in-memory methods folded
    // ---- into the live implementation, ODR violation eliminated ----
    // Console mirror switch for write() (does not change the appender chain;
    // off by default)
    void set_console_enabled(bool enabled);
    // Clear the snapshot ring buffer
    void clear();
    // Snapshot of recent entries (ring cap 1024, drop-oldest)
    std::vector<LogEntry> snapshot() const;

private:
    LogManager() = default;
    ~LogManager() = default;

    void record_entry(LogLevel level, const std::string& logger, const std::string& message);

    mutable std::mutex mutex_;
    bool initialized_ = false;
    LogLevel defaultLevel_ = LogLevel::Info;
    std::string defaultLoggerName_ = "root";
    std::unordered_map<std::string, LoggerPtr> loggers_;

    bool console_mirror_ = false;
    static constexpr std::size_t kEntryRingCapacity = 1024;
    std::vector<LogEntry> entry_ring_;

    IAppenderPtr createConsoleAppender(const ConsoleAppenderConfig& config);
    IAppenderPtr createFileAppender(const FileAppenderConfig& config);
};

// Global singleton entry point (P0-6 added the declaration: previously only
// the .cpp definition existed with no header declaration — linking held up
// only by the legacy header's ODR name collision)
LogManager& global_log_manager();

} // namespace log
} // namespace core
} // namespace apollo
