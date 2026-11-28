#pragma once

#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include <string>
#include <memory>
#include <vector>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Abstract interface for log appenders
 *
 * Defines log output targets (file, console, network, etc.)
 */
class IAppender {
public:
    virtual ~IAppender() = default;

    /**
     * @brief Append a log record
     */
    virtual void append(const LogRecord& record) = 0;

    /**
     * @brief Flush the buffer
     */
    virtual void flush() = 0;

    /**
     * @brief Set the log level filter
     */
    virtual void setLevel(LogLevel level) {
        level_ = level;
    }

    /**
     * @brief Get the log level
     */
    virtual LogLevel getLevel() const {
        return level_;
    }

    /**
     * @brief Set the format pattern
     */
    virtual void setPattern(const std::string& pattern) {
        pattern_ = pattern;
    }

    /**
     * @brief Get the format pattern
     */
    virtual const std::string& getPattern() const {
        return pattern_;
    }

    /**
     * @brief Check whether the given level is enabled
     */
    bool isEnabled(LogLevel level) const {
        return (static_cast<uint32_t>(level) & static_cast<uint32_t>(level_)) != 0;
    }

    /**
     * @brief Format a log record
     */
    std::string format(const LogRecord& record) const {
        return record.format(pattern_);
    }

protected:
    LogLevel level_ = LogLevel::All;
    std::string pattern_ = "[%Y-%m-%d %H:%M:%S.%f] [%l] [%n] %v";
};

/**
 * @brief Smart pointer type for an appender
 */
using IAppenderPtr = std::shared_ptr<IAppender>;

/**
 * @brief Appender list type
 */
using AppenderList = std::vector<IAppenderPtr>;

} // namespace log
} // namespace core
} // namespace apollo
