/**
 * @file logger.cpp
 * @brief Standard logger implementation
 */

#include "apollo/core/log/logger.hpp"
#include <algorithm>

namespace apollo {
namespace core {
namespace log {

//==============================================================================
// Logger implementation
//==============================================================================

Logger::Logger(std::string name, LogLevel level)
    : name_(std::move(name))
    , level_(level)
{
}

void Logger::log(const LogRecord& record) {
    // Check level
    if (!isEnabled(record.getLevel())) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    // Make a copy and set the logger name
    LogRecord newRecord = record;
    if (newRecord.getLoggerName().empty()) {
        newRecord.setLoggerName(name_);
    }

    // Send to all appenders
    for (auto& appender : appenders_) {
        if (appender->isEnabled(record.getLevel())) {
            appender->append(newRecord);
        }
    }
}

void Logger::flush() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (auto& appender : appenders_) {
        appender->flush();
    }
}

void Logger::addAppender(IAppenderPtr appender) {
    if (!appender) {
        return;
    }

    std::lock_guard<std::mutex> lock(mutex_);

    // Check whether it already exists
    auto it = std::find(appenders_.begin(), appenders_.end(), appender);
    if (it == appenders_.end()) {
        appenders_.push_back(appender);
    }
}

void Logger::removeAppender(IAppenderPtr appender) {
    std::lock_guard<std::mutex> lock(mutex_);
    appenders_.erase(
        std::remove(appenders_.begin(), appenders_.end(), appender),
        appenders_.end()
    );
}

void Logger::clearAppenders() {
    std::lock_guard<std::mutex> lock(mutex_);
    appenders_.clear();
}

} // namespace log
} // namespace core
} // namespace apollo
