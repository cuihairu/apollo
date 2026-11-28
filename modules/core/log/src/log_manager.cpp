/**
 * @file log_manager.cpp
 * @brief Log manager implementation (based on spdlog)
 */

#include "apollo/core/log/log_manager.h"
#include "apollo/core/log/structured.h"

#include <iostream>

// Detect whether spdlog is in use
#ifdef SPDLOG_HEADER_ONLY
    #define APOLLO_USE_SPDLOG 1
#elif defined(SPDLOG_COMPILED_LIB)
    #define APOLLO_USE_SPDLOG 1
#endif

#ifdef APOLLO_USE_SPDLOG

#include <spdlog/spdlog.h>
#include <spdlog/sinks/stdout_color_sinks.h>
#include <spdlog/sinks/rotating_file_sink.h>
#include <mutex>

namespace apollo {
namespace core {
namespace log {

//==============================================================================
// spdlog log level conversion
//==============================================================================

namespace {
    spdlog::level::level_enum toSpdlogLevel(LogLevel level) {
        switch (level) {
            case LogLevel::Trace:   return spdlog::level::trace;
            case LogLevel::Debug:   return spdlog::level::debug;
            case LogLevel::Info:    return spdlog::level::info;
            case LogLevel::Warning: return spdlog::level::warn;
            case LogLevel::Error:   return spdlog::level::err;
            case LogLevel::Fatal:   return spdlog::level::critical;
            default:                return spdlog::level::info;
        }
    }
}

//==============================================================================
// LogManager implementation (spdlog flavor)
//==============================================================================

LogManager& LogManager::instance() {
    static LogManager instance;
    return instance;
}

void LogManager::initialize(const LogManagerConfig& config) {
    // Process identity injection (§5.1 proc= key; independent of initialized_,
    // and updatable on shutdown re-entry)
    if (!config.processIdentity.empty()) {
        LogContext::set_process(config.processIdentity);
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_) {
        return;
    }

    defaultLevel_ = config.defaultLevel;
    defaultLoggerName_ = config.defaultLoggerName;

    // Set the spdlog global format
    spdlog::set_pattern("[%Y-%m-%d %H:%M:%S.%e] [%^%l%$] [%s:%#] %v");
    spdlog::set_level(toSpdlogLevel(config.defaultLevel));

    // Create sinks
    std::vector<spdlog::sink_ptr> sinks;

    if (config.consoleEnabled) {
        auto console_sink = std::make_shared<spdlog::sinks::stdout_color_sink_mt>();
        if (!config.consoleConfig.useColors) {
            console_sink->set_color_mode(spdlog::color_mode::off);
        }
        if (!config.consoleConfig.timestamp) {
            console_sink->set_pattern("[%^%l%$] %v");
        }
        sinks.push_back(console_sink);
    }

    if (config.fileEnabled && !config.fileConfig.filePath.empty()) {
        auto file_sink = std::make_shared<spdlog::sinks::rotating_file_sink_mt>(
            config.fileConfig.filePath,
            config.fileConfig.maxSize,
            config.fileConfig.maxFiles
        );
        sinks.push_back(file_sink);
    }

    if (!sinks.empty()) {
        auto default_logger = std::make_shared<spdlog::logger>(config.defaultLoggerName, sinks.begin(), sinks.end());
        spdlog::register_logger(default_logger);
        spdlog::set_default_logger(default_logger);
    }

    // Auto flush (when enabled)
    if (config.fileConfig.autoFlush) {
        spdlog::flush_on(spdlog::level::warn);
    }

    initialized_ = true;
}

void LogManager::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    spdlog::shutdown();
    loggers_.clear();
    initialized_ = false;
}

std::shared_ptr<Logger> LogManager::getDefaultLogger() {
    std::lock_guard<std::mutex> lock(mutex_);

    if (!initialized_) {
        const_cast<LogManager*>(this)->initialize(LogManagerConfig::createDefault());
    }

    auto logger = spdlog::get(defaultLoggerName_);
    return std::shared_ptr<Logger>(logger.get(), [](Logger*) {});
}

std::shared_ptr<Logger> LogManager::getLogger(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto logger = spdlog::get(name);
    return std::shared_ptr<Logger>(logger.get(), [](Logger*) {});
}

std::shared_ptr<Logger> LogManager::createLogger(const std::string& name, LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto logger = spdlog::get(name);
    if (!logger) {
        logger = std::make_shared<spdlog::logger>(name, spdlog::default_logger()->sinks());
        logger->set_level(toSpdlogLevel(level));
        spdlog::register_logger(logger);
    }
    return std::shared_ptr<Logger>(logger.get(), [](Logger*) {});
}

void LogManager::removeLogger(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (name != defaultLoggerName_) {
        spdlog::drop(name);
        loggers_.erase(name);
    }
}

bool LogManager::hasLogger(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spdlog::get(name) != nullptr;
}

std::vector<std::string> LogManager::getLoggerNames() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return spdlog::get_names();
}

void LogManager::setDefaultLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    defaultLevel_ = level;
    spdlog::set_level(toSpdlogLevel(level));
}

void LogManager::flushAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    spdlog::apply_all([](const std::shared_ptr<spdlog::logger>& logger) {
        logger->flush();
    });
}

std::shared_ptr<IAppender> LogManager::createConsoleAppender(const ConsoleAppenderConfig& config) {
    // spdlog has no Appender concept; return nullptr
    return nullptr;
}

std::shared_ptr<IAppender> LogManager::createFileAppender(const FileAppenderConfig& config) {
    // spdlog has no Appender concept; return nullptr
    return nullptr;
}

void LogManager::write(LogLevel level, std::string logger, std::string message) {
    record_entry(level, logger, message);
    auto spdlog_level = toSpdlogLevel(level);
    auto log = spdlog::get(logger);
    if (log) {
        log->log(spdlog_level, "{}", message);
    } else {
        spdlog::default_logger()->log(spdlog_level, "[{}] {}", logger, message);
    }
}

} // namespace log
} // namespace core
} // namespace apollo

#else // !APOLLO_USE_SPDLOG

// Use the built-in Logger/Appender implementation
#include "apollo/core/log/logger.hpp"
#include "apollo/core/log/console_appender.h"
#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/push_appender.h"

namespace apollo {
namespace core {
namespace log {

LogManager& LogManager::instance() {
    static LogManager instance;
    return instance;
}

void LogManager::initialize(const LogManagerConfig& config) {
    // Process identity injection (§5.1 proc= key; independent of initialized_,
    // and updatable on shutdown re-entry)
    if (!config.processIdentity.empty()) {
        LogContext::set_process(config.processIdentity);
    }

    std::lock_guard<std::mutex> lock(mutex_);

    if (initialized_) {
        return;
    }

    defaultLevel_ = config.defaultLevel;
    defaultLoggerName_ = config.defaultLoggerName;

    auto defaultLogger = std::make_shared<Logger>(defaultLoggerName_, defaultLevel_);
    if (config.consoleEnabled) {
        defaultLogger->addAppender(createConsoleAppender(config.consoleConfig));
    }
    if (config.fileEnabled) {
        defaultLogger->addAppender(createFileAppender(config.fileConfig));
    }
    if (config.pushSink) {
        // Push outlet (L4): loggers created later via createLogger copy the
        // default appender chain, so the push surface is fully covered
        defaultLogger->addAppender(std::make_shared<PushAppender>(config.pushSink));
    }

    loggers_.clear();
    loggers_.emplace(defaultLoggerName_, std::move(defaultLogger));
    initialized_ = true;
}

void LogManager::shutdown() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [_, logger] : loggers_) {
        if (logger) {
            logger->flush();
        }
    }
    loggers_.clear();
    initialized_ = false;
}

std::shared_ptr<Logger> LogManager::getDefaultLogger() {
    if (!initialized_) {
        initialize(LogManagerConfig::createDefault());
    }

    std::lock_guard<std::mutex> lock(mutex_);
    auto it = loggers_.find(defaultLoggerName_);
    return it != loggers_.end() ? it->second : nullptr;
}

std::shared_ptr<Logger> LogManager::getLogger(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = loggers_.find(name);
    return it != loggers_.end() ? it->second : nullptr;
}

std::shared_ptr<Logger> LogManager::createLogger(const std::string& name, LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);

    auto it = loggers_.find(name);
    if (it != loggers_.end()) {
        it->second->setLevel(level);
        return it->second;
    }

    auto logger = std::make_shared<Logger>(name, level);
    auto defaultIt = loggers_.find(defaultLoggerName_);
    if (defaultIt != loggers_.end() && defaultIt->second) {
        for (const auto& appender : defaultIt->second->getAppenders()) {
            logger->addAppender(appender);
        }
    }

    loggers_.emplace(name, logger);
    return logger;
}

void LogManager::removeLogger(const std::string& name) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (name != defaultLoggerName_) {
        loggers_.erase(name);
    }
}

bool LogManager::hasLogger(const std::string& name) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return loggers_.find(name) != loggers_.end();
}

std::vector<std::string> LogManager::getLoggerNames() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::string> names;
    names.reserve(loggers_.size());
    for (const auto& [name, _] : loggers_) {
        names.push_back(name);
    }
    return names;
}

void LogManager::setDefaultLevel(LogLevel level) {
    std::lock_guard<std::mutex> lock(mutex_);
    defaultLevel_ = level;
    auto it = loggers_.find(defaultLoggerName_);
    if (it != loggers_.end() && it->second) {
        it->second->setLevel(level);
    }
}

void LogManager::flushAll() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& [_, logger] : loggers_) {
        if (logger) {
            logger->flush();
        }
    }
}

std::shared_ptr<IAppender> LogManager::createConsoleAppender(const ConsoleAppenderConfig& config) {
    return std::make_shared<ConsoleAppender>(config);
}

std::shared_ptr<IAppender> LogManager::createFileAppender(const FileAppenderConfig& config) {
    return std::make_shared<FileAppender>(config);
}

void LogManager::write(LogLevel level, std::string logger, std::string message) {
    record_entry(level, logger, message);
    auto target = getLogger(logger);
    if (!target) {
        target = getDefaultLogger();
    }
    if (!target) {
        return;
    }
    target->log(LogRecord(level, std::move(message), std::move(logger)));
}

} // namespace log
} // namespace core
} // namespace apollo

#endif // APOLLO_USE_SPDLOG

namespace apollo {
namespace core {
namespace log {

// ---- Convergence surface (P0-6): the four legacy in-memory methods folded
// ---- into the live implementation ----
void LogManager::set_console_enabled(bool enabled) {
    std::lock_guard<std::mutex> lock(mutex_);
    console_mirror_ = enabled;
}

void LogManager::clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    entry_ring_.clear();
}

std::vector<LogEntry> LogManager::snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return entry_ring_;
}

void LogManager::record_entry(LogLevel level, const std::string& logger,
                              const std::string& message) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (console_mirror_) {
        std::cout << "[" << toString(level) << "] " << logger << ": " << message
                  << std::endl;
    }
    if (entry_ring_.size() >= kEntryRingCapacity) {
        entry_ring_.erase(entry_ring_.begin());
    }
    entry_ring_.push_back(LogEntry{level, logger, message});
}

LogManager& global_log_manager() {
    return LogManager::instance();
}

} // namespace log
} // namespace core
} // namespace apollo
