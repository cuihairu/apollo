#pragma once
//
// BI tap (the logging.md §5 collector duty -- the BI bypass from
// attribute-sync §8.2: a business process need not feed two outputs at once;
// BI/TLog uses a separate collection channel and is sampled/exported as a
// bypass during collection, off-budget per §5). Shape = a standalone append
// file (an external tail ships it to Kafka/ES -- Kafka sits after the
// collector, so the game process's three prohibitions are intact); raw lines
// pass through byte-identical (the BI consumer parses the six keys and kv
// section itself; the collector does no TLog field translation -- that face
// lands with the TLog event-family batch).
//
// Failure semantics (off-budget bypass): an open failure = tap disabled (serve
// degrades to a warning, startup is not blocked); a runtime write failure =
// drop the line, bump failed, and disable permanently (no retry storm) -- BI
// never becomes a runtime dependency of collection (the bypass corollary of
// §5's "collection never constitutes a runtime dependency").
//
// File layout: append to a single `<dir>/bi.log` (opened in binary mode, same
// as the serve archive face -- Windows text mode would translate newlines;
// bytes stay identical; rotation shares the collector archive rotation
// boundary and is deferred to a later batch). Threading contract: observe has
// a single writer (called directly within a serve 930 receive tick), so no
// locking. Platform-independent (pure std), also runs on Windows.

#include <cstdint>
#include <fstream>
#include <string>
#include <vector>

namespace apollo::logger {

struct BiTapConfig {
    std::string dir;                      // empty = tap disabled
    std::vector<std::string> cats;        // cat whitelist (exact match)
    std::uint32_t sample_rate_denom = 1;  // keep 1 out of every N hits (deterministic counter modulo)
};

/// Parse the cat whitelist (comma-separated; empty and whitespace-only items
/// are skipped; whitespace is stripped from each item)
std::vector<std::string> parse_bi_cats(const std::string& spec);

/// Parse the sample rate: a positive integer N (keep 1 out of every N hits);
/// unset/empty/malformed/0 falls back to 1 (keep all)
std::uint32_t parse_bi_sample_rate(const std::string& spec);

/// env assembly face: APOLLO_LOGGER_BI_DIR (unset/empty = tap disabled) +
/// APOLLO_LOGGER_BI_CATS + APOLLO_LOGGER_BI_SAMPLE_RATE
BiTapConfig bi_tap_config_from_env();

class BiTap {
public:
    explicit BiTap(BiTapConfig config);

    // Create the directory and open the append file; false = could not create
    // the dir or open the file (tap disabled)
    bool open();

    // Feed one line (structured lines only; a cat whitelist and sampling hit
    // -> append the raw line). Not open / not whitelisted = stateless immediate
    // return (a zero-overhead face).
    void observe(const std::string& line, const std::string& cat);

    bool enabled() const { return enabled_; }
    std::uint64_t exported() const { return exported_; }
    std::uint64_t sampled_out() const { return sampled_out_; }
    std::uint64_t failed() const { return failed_; }

private:
    BiTapConfig config_;
    bool enabled_ = false;
    bool broken_ = false;  // permanently disabled after a write failure (off-budget bypass never retries)
    std::uint64_t counter_ = 0;  // whitelist hit count (modulo base for sampling)
    std::uint64_t exported_ = 0;
    std::uint64_t sampled_out_ = 0;
    std::uint64_t failed_ = 0;
    std::ofstream out_;
};

}  // namespace apollo::logger
