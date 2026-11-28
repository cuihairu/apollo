/**
 * @file structured.cpp
 * @brief Structured line formatting and process-wide log context
 * (logging.md §5.1 P3 batch)
 */

#include "apollo/core/log/structured.h"
#include "apollo/core/log/log_level.h"

#include <atomic>
#include <chrono>
#include <mutex>

namespace apollo {
namespace core {
namespace log {

namespace {

std::mutex g_process_mutex;
std::string g_process;
std::atomic<std::uint64_t> g_tick{0};

// Safe value character set: [A-Za-z0-9_.:/@+-]. Anything else requires
// quoting (including whitespace, =, ", \, control characters and multibyte
// UTF-8 — UTF-8 bytes are preserved verbatim inside quotes).
bool isSafeValueChar(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '_' || c == '.' || c == ':' || c == '/' || c == '@' || c == '+' || c == '-';
}

bool needsQuote(const std::string& value) {
    if (value.empty()) {
        return false;  // empty value follows key= directly, unquoted
    }
    for (char c : value) {
        if (!isSafeValueChar(c)) {
            return true;
        }
    }
    return false;
}

std::string escapeQuoted(const std::string& value) {
    std::string out;
    out.reserve(value.size() + 2);
    out.push_back('"');
    for (char c : value) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7f) {
                    out.push_back('?');  // other control chars degrade to a
                                         // placeholder so line-based tail is
                                         // not truncated
                } else {
                    out.push_back(c);
                }
        }
    }
    out.push_back('"');
    return out;
}

std::string formatValue(const std::string& value) {
    if (value.empty() || !needsQuote(value)) {
        return value;
    }
    return escapeQuoted(value);
}

// Key sanitizing: replace anything outside [A-Za-z0-9_.] with '_', and use
// '_' for an empty key (a stable key set is the external-ingestion indexing
// contract).
std::string sanitizeKey(const std::string& key) {
    if (key.empty()) {
        return "_";
    }
    std::string out = key;
    for (char& c : out) {
        const bool ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                        (c >= '0' && c <= '9') || c == '_' || c == '.';
        if (!ok) {
            c = '_';
        }
    }
    return out;
}

} // namespace

//==============================================================================
// LogContext implementation
//==============================================================================

void LogContext::set_process(std::string proc) {
    std::lock_guard<std::mutex> lock(g_process_mutex);
    g_process = std::move(proc);
}

std::string LogContext::process() {
    std::lock_guard<std::mutex> lock(g_process_mutex);
    return g_process;
}

void LogContext::set_tick(std::uint64_t tick) noexcept {
    g_tick.store(tick, std::memory_order_relaxed);
}

std::uint64_t LogContext::tick() noexcept {
    return g_tick.load(std::memory_order_relaxed);
}

//==============================================================================
// Structured line formatting
//==============================================================================

std::string to_structured_line(const LogRecord& record) {
    const auto wall_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                             record.getTimestamp().time_since_epoch())
                             .count();

    std::string out;
    out.reserve(96 + record.getMessage().size());
    out += "ts=";
    out += std::to_string(wall_ms);
    out += " level=";
    out += toString(record.getLevel());

    const std::string proc = LogContext::process();
    out += " proc=";
    out += formatValue(proc.empty() ? std::string("-") : proc);
    out += " tick=";
    out += std::to_string(LogContext::tick());

    out += " cat=";
    out += formatValue(record.getLoggerName().empty() ? std::string("-")
                                                      : record.getLoggerName());
    out += " msg=";
    out += formatValue(record.getMessage());

    if (!record.getFile().empty()) {
        out += " src=";
        out += formatValue(record.getFile() + ":" + std::to_string(record.getLine()));
    }
    for (const auto& kv : record.getKv()) {
        out.push_back(' ');
        out += sanitizeKey(kv.first);
        out.push_back('=');
        out += formatValue(kv.second);
    }
    return out;
}

} // namespace log
} // namespace core
} // namespace apollo
