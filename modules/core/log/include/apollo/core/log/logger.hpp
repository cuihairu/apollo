#pragma once

#include "apollo/core/log/logger.h"
#include "apollo/core/log/appender.h"
#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include <memory>
#include <string>
#include <vector>
#include <mutex>
#include <source_location>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Standard logger implementation
 *
 * Supports multiple appenders; each log record is sent to all appenders
 */
class Logger : public ILogger {
public:
    /**
     * @brief Constructor
     */
    Logger(std::string name, LogLevel level = LogLevel::All);

    /**
     * @brief Destructor
     */
    ~Logger() override = default;

    /**
     * @brief Write a log record
     */
    void log(const LogRecord& record) override;

    /**
     * @brief Flush buffers
     */
    void flush() override;

    /**
     * @brief Get the logger name
     */
    const std::string& getName() const override { return name_; }

    /**
     * @brief Set the log level
     */
    void setLevel(LogLevel level) override { level_ = level; }

    /**
     * @brief Get the log level
     */
    LogLevel getLevel() const override { return level_; }

    /**
     * @brief Check whether a given level is enabled
     */
    bool isEnabled(LogLevel level) const override {
        return (static_cast<uint32_t>(level) & static_cast<uint32_t>(level_)) != 0;
    }

    /**
     * @brief Add an appender
     */
    void addAppender(IAppenderPtr appender);

    /**
     * @brief Remove an appender
     */
    void removeAppender(IAppenderPtr appender);

    /**
     * @brief Get all appenders
     */
    const AppenderList& getAppenders() const { return appenders_; }

    /**
     * @brief Clear all appenders
     */
    void clearAppenders();

private:
    std::string name_;
    LogLevel level_;
    AppenderList appenders_;
    mutable std::mutex mutex_;
};

/**
 * @brief Logger smart pointer type
 */
using LoggerPtr = std::shared_ptr<Logger>;

} // namespace log
} // namespace core
} // namespace apollo
