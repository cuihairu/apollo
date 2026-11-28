#pragma once

#include "apollo/core/log/appender.h"
#include <mutex>
#include <iostream>
#include <string>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Console color support
 */
enum class ConsoleColor {
    Default,
    Black,
    Red,
    Green,
    Yellow,
    Blue,
    Magenta,
    Cyan,
    White
};

/**
 * @brief Console appender configuration
 */
struct ConsoleAppenderConfig {
    bool useColor = true;              ///< Whether to use colors
    bool useStderr = false;            ///< Write to stderr instead of stdout
    bool flushOnWrite = false;         ///< Flush immediately after each write

    // Color mapping
    ConsoleColor debugColor = ConsoleColor::Cyan;
    ConsoleColor infoColor = ConsoleColor::Green;
    ConsoleColor warningColor = ConsoleColor::Yellow;
    ConsoleColor errorColor = ConsoleColor::Red;
    ConsoleColor criticalColor = ConsoleColor::Magenta;
};

/**
 * @brief Console log appender
 *
 * Writes logs to standard output or standard error
 * Supports colored output (optional)
 */
class ConsoleAppender : public IAppender {
public:
    /**
     * @brief Constructor
     */
    explicit ConsoleAppender(const ConsoleAppenderConfig& config = ConsoleAppenderConfig{});

    /**
     * @brief Destructor
     */
    ~ConsoleAppender() override = default;

    /**
     * @brief Append a log record
     */
    void append(const LogRecord& record) override;

    /**
     * @brief Flush the buffer
     */
    void flush() override;

    /**
     * @brief Get the configuration
     */
    const ConsoleAppenderConfig& getConfig() const { return config_; }

    /**
     * @brief Set the configuration
     */
    void setConfig(const ConsoleAppenderConfig& config) { config_ = config; }

private:
    ConsoleAppenderConfig config_;
    mutable std::mutex mutex_;

    /**
     * @brief Set the console color
     */
    void setColor(ConsoleColor color);

    /**
     * @brief Reset the console color
     */
    void resetColor();

    /**
     * @brief Get the color corresponding to a log level
     */
    ConsoleColor getColorForLevel(LogLevel level) const;

    /**
     * @brief Get the output stream
     */
    std::ostream& getStream();
};

/**
 * @brief Smart pointer type for the console appender
 */
using ConsoleAppenderPtr = std::shared_ptr<ConsoleAppender>;

} // namespace log
} // namespace core
} // namespace apollo
