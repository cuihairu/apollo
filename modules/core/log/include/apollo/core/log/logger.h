#pragma once

#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include <string>
#include <memory>
#include <string_view>
#include <source_location>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Abstract logger interface
 *
 * Defines the essential functionality every logger must implement
 */
class ILogger {
public:
    virtual ~ILogger() = default;

    /**
     * @brief Write a log record
     */
    virtual void log(const LogRecord& record) = 0;

    /**
     * @brief Flush buffers
     */
    virtual void flush() = 0;

    /**
     * @brief Get the logger name
     */
    virtual const std::string& getName() const = 0;

    /**
     * @brief Set the log level
     */
    virtual void setLevel(LogLevel level) = 0;

    /**
     * @brief Get the log level
     */
    virtual LogLevel getLevel() const = 0;

    /**
     * @brief Check whether a given level is enabled
     */
    virtual bool isEnabled(LogLevel level) const = 0;

    // Convenience logging methods
    void debug(const std::string& msg,
               std::source_location loc = std::source_location::current()) {
        log(LogLevel::Debug, msg, loc);
    }

    void info(const std::string& msg,
              std::source_location loc = std::source_location::current()) {
        log(LogLevel::Info, msg, loc);
    }

    void warning(const std::string& msg,
                 std::source_location loc = std::source_location::current()) {
        log(LogLevel::Warning, msg, loc);
    }

    void error(const std::string& msg,
               std::source_location loc = std::source_location::current()) {
        log(LogLevel::Error, msg, loc);
    }

    void critical(const std::string& msg,
                  std::source_location loc = std::source_location::current()) {
        log(LogLevel::Critical, msg, loc);
    }

protected:
    void log(LogLevel level, const std::string& msg,
             std::source_location loc) {
        if (!isEnabled(level)) return;
        LogRecord record(level, msg, getName(),
                        loc.file_name(), loc.line(), loc.function_name());
        log(record);
    }
};

/**
 * @brief Logger smart pointer type
 */
using ILoggerPtr = std::shared_ptr<ILogger>;

} // namespace log
} // namespace core
} // namespace apollo
