// LoggerApp retrieval-face tests (ADR-013 batch L3, logger-app.md §6):
//   the read side of structured lines (mirroring the write-side contract),
//   retrieval filters (proc/level/ts/cat),
//   directory ingestion (FileAppender structuredOutput -> flush to disk ->
//   ingest, full chain),
//   the push seam pushing nothing (v1 keeps the interface unimplemented).
// Direct wiring convention same as scene_tests (no GTest; plain asserts +
// main summary).
#include "logger/logger_app.hpp"
#include "logger/push_sink.hpp"
#include "logger/structured_line.hpp"

#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include "apollo/core/log/structured.h"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                          \
    do {                                                                                \
        if (!(cond)) {                                                                  \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "                  \
                      << __LINE__ << std::endl;                                         \
            ++g_failures;                                                               \
            return false;                                                               \
        }                                                                               \
    } while (0)

namespace {

int g_failures = 0;

using logger::IngestStats;
using logger::IPushSink;
using logger::level_rank;
using logger::LoggerApp;
using logger::NullPushSink;
using logger::parse_structured_line;
using logger::RetrievalFilter;
using logger::StructuredLine;

using apollo::core::log::FileAppender;
using apollo::core::log::FileAppenderConfig;
using apollo::core::log::LogContext;
using apollo::core::log::LogLevel;
using apollo::core::log::LogRecord;
using apollo::core::log::to_structured_line;

// ---------- Read side: write-side lines parsed back ----------

bool test_parse_round_trip_plain() {
    LogContext::set_process("world");
    LogContext::set_tick(7);
    LogRecord record(LogLevel::Info, "starting server", "world");
    const std::string line = to_structured_line(record);

    StructuredLine parsed;
    TEST_ASSERT(parse_structured_line(line, &parsed), "plain line parses");
    TEST_ASSERT(parsed.level == "INFO", "level round trip");
    TEST_ASSERT(parsed.proc == "world", "proc round trip");
    TEST_ASSERT(parsed.tick == 7, "tick round trip");
    TEST_ASSERT(parsed.cat == "world", "cat round trip");
    TEST_ASSERT(parsed.msg == "starting server", "msg round trip");
    TEST_ASSERT(parsed.ts > 0, "ts positive");
    TEST_ASSERT(parsed.kv.empty(), "no kv without src");
    return true;
}

bool test_parse_round_trip_quoted_and_kv() {
    // Values containing spaces/=/quotes/CJK -> the write side quotes + escapes; the kv extension section includes src
    LogContext::set_process("baseappmgr");
    LogContext::set_tick(0);
    LogRecord record(LogLevel::Warning,
                     "收敛开放：reported=2/3 (note a=\"q\" b=\\c)", "recovery");
    record.setLocation("src/main.cpp", 42, "fn");
    record.setKv("extra key", "x y");
    const std::string line = to_structured_line(record);

    StructuredLine parsed;
    TEST_ASSERT(parse_structured_line(line, &parsed), "quoted line parses");
    TEST_ASSERT(parsed.level == "WARN", "warn level");
    TEST_ASSERT(parsed.proc == "baseappmgr", "proc");
    TEST_ASSERT(parsed.cat == "recovery", "cat");
    TEST_ASSERT(parsed.msg == "收敛开放：reported=2/3 (note a=\"q\" b=\\c)",
                "msg escapes round trip");
    TEST_ASSERT(parsed.src() == "src/main.cpp:42", "src kv round trip");
    TEST_ASSERT(parsed.kv.size() == 2, "two kv pairs");
    // Keys are sanitized by the write side (anything outside [A-Za-z0-9_.] becomes _, the §5.1 stable key-set contract); the read side reads them back verbatim
    TEST_ASSERT(parsed.kv.back().first == "extra_key", "kv key sanitized");
    TEST_ASSERT(parsed.kv.back().second == "x y", "kv value round trip");
    return true;
}

bool test_parse_control_and_empty_values() {
    // Control characters degrade to placeholders (\n -> placeholder, read back
    // as-is), empty values as key=,
    // tab escapes restored
    LogRecord record(LogLevel::Error, "a\tb", "t");
    const std::string line = to_structured_line(record);
    StructuredLine parsed;
    TEST_ASSERT(parse_structured_line(line, &parsed), "tab-escaped parses");
    TEST_ASSERT(parsed.msg == "a\tb", "tab round trip");

    // Empty value: hand-written line (msg= followed directly by whitespace) -- the write side does not quote empty values
    const std::string empty_msg =
        "ts=1 level=INFO proc=p tick=0 cat=c msg= src=f:1";
    TEST_ASSERT(parse_structured_line(empty_msg, &parsed), "empty msg parses");
    TEST_ASSERT(parsed.msg.empty(), "empty msg value");
    TEST_ASSERT(parsed.src() == "f:1", "src after empty msg");
    return true;
}

bool test_parse_malformed_lines() {
    StructuredLine parsed;
    TEST_ASSERT(!parse_structured_line("", &parsed), "empty line rejected");
    TEST_ASSERT(!parse_structured_line("not structured at all", &parsed),
                "plain text rejected");
    TEST_ASSERT(!parse_structured_line("ts=1 level=INFO proc=p tick=0 cat=c",
                                       &parsed),
                "five keys rejected");
    TEST_ASSERT(!parse_structured_line(
                    "ts=abc level=INFO proc=p tick=0 cat=c msg=m", &parsed),
                "non-numeric ts rejected");
    TEST_ASSERT(
        !parse_structured_line("ts=1 level=INFO proc=p tick=0 cat=c msg=\"open",
                               &parsed),
        "unterminated quote rejected");
    TEST_ASSERT(!parse_structured_line("ts=", &parsed), "key only rejected");
    TEST_ASSERT(!parse_structured_line(
                    "ts=1 level=INFO proc=p tick=0 msg=m tick=1", &parsed),
                "missing cat rejected");  // Missing cat = the six keys are incomplete (a second tick occurrence does not count)
    return true;
}

// ---------- Retrieval filters ----------

bool test_level_rank() {
    TEST_ASSERT(level_rank("DEBUG") == 0, "debug rank");
    TEST_ASSERT(level_rank("INFO") == 1, "info rank");
    TEST_ASSERT(level_rank("WARN") == 2, "warn rank");
    TEST_ASSERT(level_rank("ERROR") == 3, "error rank");
    TEST_ASSERT(level_rank("CRITICAL") == 4, "critical rank");
    TEST_ASSERT(level_rank("UNKNOWN") == -1, "unknown rank");
    return true;
}

StructuredLine make_line(std::uint64_t ts, const char* level, const char* proc,
                         const char* cat) {
    StructuredLine line;
    line.ts = ts;
    line.level = level;
    line.proc = proc;
    line.tick = 0;
    line.cat = cat;
    line.msg = "m";
    return line;
}

bool test_filter_dimensions() {
    RetrievalFilter filter;
    TEST_ASSERT(filter.passes(make_line(100, "INFO", "world", "world")),
                "empty filter passes all");

    filter.min_level = level_rank("WARN");
    TEST_ASSERT(!filter.passes(make_line(100, "INFO", "world", "world")),
                "info below warn threshold");
    TEST_ASSERT(filter.passes(make_line(100, "WARN", "world", "world")),
                "warn at threshold");
    TEST_ASSERT(filter.passes(make_line(100, "ERROR", "world", "world")),
                "error above threshold");

    RetrievalFilter proc_filter;
    proc_filter.proc = "world";
    TEST_ASSERT(proc_filter.passes(make_line(1, "INFO", "world", "x")),
                "proc match");
    TEST_ASSERT(!proc_filter.passes(make_line(1, "INFO", "base", "x")),
                "proc mismatch");

    RetrievalFilter cat_filter;
    cat_filter.cat = "recovery";
    TEST_ASSERT(cat_filter.passes(make_line(1, "INFO", "x", "recovery")),
                "cat match");
    TEST_ASSERT(!cat_filter.passes(make_line(1, "INFO", "x", "mirror")),
                "cat mismatch");

    RetrievalFilter time_filter;
    time_filter.since_ms = 100;
    time_filter.until_ms = 200;
    TEST_ASSERT(time_filter.passes(make_line(100, "INFO", "x", "y")),
                "since inclusive");
    TEST_ASSERT(time_filter.passes(make_line(200, "INFO", "x", "y")),
                "until inclusive");
    TEST_ASSERT(!time_filter.passes(make_line(99, "INFO", "x", "y")),
                "before since rejected");
    TEST_ASSERT(!time_filter.passes(make_line(201, "INFO", "x", "y")),
                "after until rejected");
    return true;
}

// ---------- Directory ingestion, full chain: FileAppender flush to disk -> ingest ----------

class CollectSink final : public IPushSink {
public:
    std::vector<StructuredLine> records;
    void on_record(const StructuredLine& record) override {
        records.push_back(record);
    }
};

bool test_ingest_dir_from_real_appender() {
    namespace fs = std::filesystem;
    const auto suffix = std::chrono::steady_clock::now().time_since_epoch().count();
    const fs::path dir =
        fs::temp_directory_path() / ("logger_test_" + std::to_string(suffix));
    fs::remove_all(dir);
    fs::create_directories(dir);

    FileAppenderConfig config;
    config.directory = dir.string();
    config.baseName = "world";
    config.structuredOutput = true;
    LogContext::set_process("world");
    LogContext::set_tick(3);
    {
        FileAppender appender(config);
        LogRecord info(LogLevel::Info, "first line", "world");
        appender.append(info);
        LogRecord warn(LogLevel::Warning, "second line", "recovery");
        warn.setLocation("a.cpp", 9, "fn");
        appender.append(warn);
    }  // The appender destructor closes the stream -- the read side starts only after the source of truth is settled

    CollectSink sink;
    const IngestStats stats = ingest_dir(dir.string(), sink);
    TEST_ASSERT(stats.files == 1, "one file ingested");
    TEST_ASSERT(stats.parsed == 2, "two lines parsed");
    TEST_ASSERT(stats.skipped == 0, "nothing skipped");
    TEST_ASSERT(sink.records.size() == 2, "both records sunk");
    TEST_ASSERT(sink.records[0].level == "INFO" && sink.records[0].msg == "first line",
                "first record fields");
    TEST_ASSERT(sink.records[0].proc == "world" && sink.records[0].tick == 3,
                "proc/tick context");
    TEST_ASSERT(sink.records[1].level == "WARN", "second record level");
    TEST_ASSERT(sink.records[1].src() == "a.cpp:9", "second record src");

    // Unstructured line count: human-readable lines mixed in
    const fs::path stray = dir / "human.log";
    std::ofstream out(stray);
    out << "plain human line" << std::endl;
    out.close();
    CollectSink sink2;
    const IngestStats stats2 = ingest_dir(dir.string(), sink2);
    TEST_ASSERT(stats2.files == 2, "two files seen");
    TEST_ASSERT(stats2.parsed == 2, "structured lines still parsed");
    TEST_ASSERT(stats2.skipped == 1, "human line skipped");

    // Missing directory = empty statistics, no crash
    const IngestStats none = ingest_dir((dir / "nope").string(), sink2);
    TEST_ASSERT(none.files == 0 && none.parsed == 0, "missing dir empty stats");

    fs::remove_all(dir);
    return true;
}

bool test_null_push_sink_seam() {
    // v1 seam: the no-op push implementation has zero side effects (ADR-013 keeps push as an unimplemented interface)
    NullPushSink sink;
    sink.on_record(make_line(1, "INFO", "p", "c"));
    return true;
}

bool test_logger_app_help_runs() {
    // run(--help) walks the whole argument face: exit 0 (stdout captured by ctest)
    LoggerApp app;
    char argv0[] = "logger";
    char argv1[] = "--help";
    char* argv[] = {argv0, argv1, nullptr};
    TEST_ASSERT(app.run(2, argv) == 0, "help exits zero");
    return true;
}

} // namespace

int main() {
    struct Case {
        const char* name;
        bool (*fn)();
    };
    const Case cases[] = {
        {"parse_round_trip_plain", test_parse_round_trip_plain},
        {"parse_round_trip_quoted_and_kv", test_parse_round_trip_quoted_and_kv},
        {"parse_control_and_empty_values", test_parse_control_and_empty_values},
        {"parse_malformed_lines", test_parse_malformed_lines},
        {"level_rank", test_level_rank},
        {"filter_dimensions", test_filter_dimensions},
        {"ingest_dir_from_real_appender", test_ingest_dir_from_real_appender},
        {"null_push_sink_seam", test_null_push_sink_seam},
        {"logger_app_help_runs", test_logger_app_help_runs},
    };
    for (const auto& c : cases) {
        const int before = g_failures;
        const bool ok = c.fn();
        const bool passed = ok && g_failures == before;
        std::cout << (passed ? "[ PASS ] " : "[ FAIL ] ") << c.name << std::endl;
    }
    if (g_failures > 0) {
        std::cout << g_failures << " assertion(s) failed" << std::endl;
        return 1;
    }
    std::cout << "all logger retrieval tests passed" << std::endl;
    return 0;
}
