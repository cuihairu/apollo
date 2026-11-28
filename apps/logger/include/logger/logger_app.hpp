#pragma once
//
// LoggerApp -- the log collection process shell (ADR-013 charter;
// term-contract §1.3 pins this as the contract code identity, independent of
// directory names).
//
// v1 = read-only aggregation (tail pull, logger-app.md §3(a)):
//   scan   one-shot retrieval: read *.log under a directory -> parse ->
//          filter (proc/level/ts/cat) -> pass raw lines to stdout;
//   follow tail mode: poll the directory periodically, incrementally read new
//          lines and emit them through the same filter (the fleet aggregation
//          face; dev_fleet roster entry).
// Responsibility boundary: archiving/rotation reuse the existing FileAppender
// behavior (logger does not take it over); the three prohibitions = never open
// any port (no UDP/TCP listening).

#include "logger/push_sink.hpp"
#include "logger/structured_line.hpp"

#include <cstdint>
#include <map>
#include <string>

namespace logger {

// Level ordering (for retrieval thresholds): DEBUG < INFO < WARN < ERROR <
// CRITICAL; unknown names (including "-") return -1
int level_rank(const std::string& name);

struct RetrievalFilter {
    std::string proc;            // empty = no filtering
    std::string cat;             // empty = no filtering
    int min_level = -1;          // -1 = no filtering; otherwise an inclusive level_rank threshold
    std::uint64_t since_ms = 0;  // 0 = unbounded; requires ts >= since_ms
    std::uint64_t until_ms = 0;  // 0 = unbounded; requires ts <= until_ms

    bool passes(const StructuredLine& line) const;
};

// Directory ingestion statistics
struct IngestStats {
    std::size_t files = 0;
    std::size_t parsed = 0;
    std::size_t skipped = 0;  // non-structured lines (partial lines / human-readable lines / foreign lines)
};

// Read every *.log under dir (sorted by file name), parse line by line, and
// pass the results through sink; a missing directory yields empty stats.
IngestStats ingest_dir(const std::string& dir, IPushSink& sink);

class LoggerApp {
public:
    // Command-line entry point: parse arguments -> scan/follow; returns the
    // process exit code
    int run(int argc, char* argv[]);

private:
    int run_scan(const std::string& dir, const RetrievalFilter& filter);
    int run_follow(const std::string& dir, const RetrievalFilter& filter,
                   std::uint32_t interval_ms);
    // One incremental read round (used by follow): tracks offsets per file and
    // only processes complete lines produced since last time
    void poll_once(const std::string& dir, const RetrievalFilter& filter,
                   std::map<std::string, std::streamoff>* offsets);
};

} // namespace logger
