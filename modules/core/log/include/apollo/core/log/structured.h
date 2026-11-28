#pragma once
//
// Structured line format (settled by the logging.md §5.1 P3 batch —
// "stable key set, quoting rules into the P3 batch" landed by that batch).
//
// Line format (logfmt family, natively parsed by collectors like
// filebeat/fluent-bit):
//   ts=<wall_ms> level=<LEVEL> proc=<proc> tick=<n> cat=<logger> msg=<msg>
//   [<space-separated kv pairs>...]
//
// Stable key set (six keys, fixed order — the external-ingestion parsing
// contract; changing the key set requires changing logging §5.1 first):
//   ts    wall clock in milliseconds (epoch ms, always numeric, unquoted)
//   level DEBUG/INFO/WARN/ERROR/CRITICAL (log_level.h toString terms)
//   proc  process identity (LogManagerConfig::processIdentity set once at
//         startup; "-" when unset)
//   tick  frame number (LogContext::set_tick each frame of the main loop; 0
//         when not wired)
//   cat   logger name ("-" when empty)
//   msg   message (see quoting rules)
// Followed by the kv extension segment (including provenance
// src=<file>:<line>, emitted first when the LogRecord carries a file).
//
// Quoting rules (general for kv pairs — settled this batch):
//   - Keys are sanitized to always be legal: any character outside
//     [A-Za-z0-9_.] is replaced with '_' (a stable key set is the
//     external-ingestion indexing contract; an illegal key is pollution);
//   - Empty-string value → `key=` immediately after;
//   - A value containing whitespace, '=', '"', '\', control characters, or
//     any character outside [A-Za-z0-9_.:/@+-] → wrap in double quotes;
//     inside, '"'→\", '\'→\\, newline/CR/tab→\n/\r/\t, and remaining C0
//     control characters are replaced with '?' (a line-based tail must never
//     be truncated by a value);
//   - Otherwise emitted verbatim unquoted (zero overhead for the safe
//     character set).
//
// Landing surface (this batch's boundary): the
// FileAppenderConfig::structuredOutput switch (off by default, zero breakage
// for existing human-readable consumers; turned on by the apps/LoggerApp
// wiring batch); console stays human-readable (external ingestion tails only
// read files); the spdlog branch is not wired (no spdlog in this
// environment, builtin is the only live path — vcpkg.json has zero spdlog
// entries as proof).

#include <cstdint>
#include <string>

#include "apollo/core/log/log_record.h"

namespace apollo {
namespace core {
namespace log {

/**
 * @brief Process-wide log context
 *
 * proc is set once at startup (or indirectly via
 * LogManagerConfig::processIdentity); tick is updated every frame of the
 * main loop. Atomic/locked reads and writes, writable and readable from any
 * thread.
 */
class LogContext {
public:
    static void set_process(std::string proc);
    static std::string process();
    static void set_tick(std::uint64_t tick) noexcept;
    static std::uint64_t tick() noexcept;
};

/**
 * @brief Structured line formatting (§5.1 key set + quoting rules)
 */
std::string to_structured_line(const LogRecord& record);

} // namespace log
} // namespace core
} // namespace apollo
