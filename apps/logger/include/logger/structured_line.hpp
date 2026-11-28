#pragma once
//
// Structured line parsing (logger retrieval face v1; the read-side mirror of
// logging.md §5.1).
//
// Contract source of truth =
// modules/core/log/include/apollo/core/log/structured.h (write side: six keys
// in a fixed order + kv extension section + quoting rules). This file is the
// read side: whatever the write side encodes, the read side restores -- the two
// must not drift apart; change the structured.h header comment and
// logging.md §5.1 first when changing the contract.
//
// Line format:
//   ts=<wall_ms> level=<LEVEL> proc=<proc> tick=<n> cat=<logger> msg=<msg>
//   [<space-separated kv pairs>...]
//
// Parsing rules (inverse of the write-side quoting rules):
//   - whitespace splits kv pairs; a key runs up to '='; an empty value gives
//     `key=` (zero length);
//   - a double-quoted value resolves inner \" to ", \\ to \, and \n/\r/\t to
//     their control characters; any other \x becomes x (lenient read: the write
//     side only ever produces those five escapes);
//   - unterminated quote / dangling escape / missing '=' / six keys not all
//     present -> not a structured line, return false
//    (a partial tail line, a human-readable line, and a foreign line all take
//    this path).

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace logger {

struct StructuredLine {
    std::uint64_t ts = 0;   // wall-clock milliseconds (epoch ms)
    std::string level;      // DEBUG/INFO/WARN/ERROR/CRITICAL
    std::string proc;       // process identity (unset means "-", kept faithful, never normalized)
    std::uint64_t tick = 0;
    std::string cat;        // logger name (empty means "-")
    std::string msg;
    std::vector<std::pair<std::string, std::string>> kv;  // extension section (includes src)

    // Convenience traceability view: the value of the src= extension (empty
    // string when absent)
    std::string src() const;
};

// Parse one structured line; out must not be null. On failure the contents of
// *out are meaningless.
bool parse_structured_line(const std::string& line, StructuredLine* out);

} // namespace logger
