#pragma once

#include <cstdint>
#include <string>

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Log level enumeration
 */
enum class LogLevel : uint32_t {
    None     = 0x0000,  ///< logging disabled
    Debug    = 0x0001,  ///< debug information
    Info     = 0x0002,  ///< general information
    Warning  = 0x0004,  ///< warning information
    Error    = 0x0008,  ///< error information
    Critical = 0x0010,  ///< critical error
    All      = 0xFFFF   ///< all levels
};

/**
 * @brief Convert a log level to string
 */
inline const char* toString(LogLevel level) {
    switch (level) {
        case LogLevel::Debug:    return "DEBUG";
        case LogLevel::Info:     return "INFO";
        case LogLevel::Warning:  return "WARN";
        case LogLevel::Error:    return "ERROR";
        case LogLevel::Critical: return "CRITICAL";
        case LogLevel::None:
        case LogLevel::All:      return "NONE";
        default:                 return "UNKNOWN";
    }
}

/**
 * @brief Convert a string to a log level
 */
inline LogLevel fromString(const std::string& str) {
    if (str == "DEBUG")    return LogLevel::Debug;
    if (str == "INFO")     return LogLevel::Info;
    if (str == "WARN" || str == "WARNING") return LogLevel::Warning;
    if (str == "ERROR")    return LogLevel::Error;
    if (str == "CRITICAL" || str == "FATAL") return LogLevel::Critical;
    return LogLevel::Info;
}

/**
 * @brief Bitwise operator support (for combining multiple levels)
 */
inline LogLevel operator|(LogLevel a, LogLevel b) {
    return static_cast<LogLevel>(static_cast<uint32_t>(a) | static_cast<uint32_t>(b));
}

inline LogLevel operator&(LogLevel a, LogLevel b) {
    return static_cast<LogLevel>(static_cast<uint32_t>(a) & static_cast<uint32_t>(b));
}

inline bool hasLevel(LogLevel mask, LogLevel level) {
    return (static_cast<uint32_t>(mask) & static_cast<uint32_t>(level)) != 0;
}

} // namespace log
} // namespace core
} // namespace apollo
