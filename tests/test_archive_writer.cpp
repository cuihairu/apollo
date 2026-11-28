// ArchiveWriter unit tests (collector archive rolling batch, P3-3 handoff ③):
// day-boundary rollover (close old / open new under today's name),
// same-day restart resume, retention cleanup (prune only this base's
// <base>_*.log), env retention parsing. Fake dates injected at the date
// seams force day crossings without waiting on the real clock.
// No GTest: plain-assert + main aggregation.
// Windows handle discipline: the writer's inner scope destructs first
// (closing the handle) before clearing the directory — while the handle is
// alive, remove_all on a locked file throws filesystem_error, and an
// uncaught one is 0xc0000409.
#include "logger/archive_writer.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace {

int g_failures = 0;

#define TEST_ASSERT(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "             \
                      << __LINE__ << std::endl;                                    \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (0)

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

std::vector<std::string> log_files(const std::string& dir) {
    std::vector<std::string> names;
    std::error_code ec;
    for (const auto& entry : fs::directory_iterator(dir, ec)) {
        if (entry.is_regular_file() && entry.path().extension() == ".log") {
            names.push_back(entry.path().filename().string());
        }
    }
    std::sort(names.begin(), names.end());
    return names;
}

// Temporary directory: fixed name + initial residue cleanup (ctest runs serially, no parallel collision surface)
std::string temp_dir(const char* tag) {
    const std::string dir =
        (fs::temp_directory_path()
         / ("apollo_archive_tests_" + std::string(tag))).string();
    std::error_code ec;
    fs::remove_all(dir, ec);
    return dir;
}

// ---------- Open + write line-by-line (flush makes lines immediately visible) ----------

bool test_open_and_write() {
    std::cout << "Running: test_open_and_write..." << std::endl;
    const std::string dir = temp_dir("basic");
    {
        logger::ArchiveWriter writer({dir, "collector", 0});
        writer.set_date_provider([] { return "20261013"; });
        TEST_ASSERT(writer.open(), "open succeeded");
        TEST_ASSERT(writer.current_path().find("collector_20261013.log") != std::string::npos,
                    "dated file name");

        writer.write_line("ts=1 level=INFO proc=gw msg=hello");
        writer.write_line("ts=2 level=INFO proc=gw msg=world");

        // Per-line flush: readable without an explicit close (scan/follow immediacy contract)
        const std::string content = slurp(writer.current_path());
        TEST_ASSERT(content == "ts=1 level=INFO proc=gw msg=hello\n"
                               "ts=2 level=INFO proc=gw msg=world\n",
                    "lines flushed per write");
        TEST_ASSERT(log_files(dir).size() == 1, "single dated file");
    }  // Release the handle before deleting the directory

    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Day-boundary rollover: close old / open new under today's name, old file left as-is ----------

bool test_day_rollover() {
    std::cout << "Running: test_day_rollover..." << std::endl;
    const std::string dir = temp_dir("rollover");
    std::string today = "20261013";
    {
        logger::ArchiveWriter writer({dir, "collector", 0});
        writer.set_date_provider([&today] { return today; });
        TEST_ASSERT(writer.open(), "open succeeded");
        writer.write_line("day one");

        today = "20261014";  // day boundary
        writer.write_line("day two");

        const auto files = log_files(dir);
        TEST_ASSERT(files.size() == 2, "two dated files after rollover");
        TEST_ASSERT(files[0] == "collector_20261013.log" && files[1] == "collector_20261014.log",
                    "one file per day");
        TEST_ASSERT(slurp((fs::path(dir) / files[0]).string()) == "day one\n",
                    "old file untouched");
        TEST_ASSERT(slurp((fs::path(dir) / files[1]).string()) == "day two\n",
                    "new file has new line");
        TEST_ASSERT(writer.current_path().find("20261014") != std::string::npos,
                    "current path advanced");
    }  // Release the handle before deleting the directory

    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Same-day restart: app mode resumes without truncating ----------

bool test_same_day_restart_appends() {
    std::cout << "Running: test_same_day_restart_appends..." << std::endl;
    const std::string dir = temp_dir("restart");
    {
        logger::ArchiveWriter writer({dir, "collector", 0});
        writer.set_date_provider([] { return "20261013"; });
        TEST_ASSERT(writer.open(), "first open");
        writer.write_line("before restart");
    }
    {
        logger::ArchiveWriter writer({dir, "collector", 0});
        writer.set_date_provider([] { return "20261013"; });
        TEST_ASSERT(writer.open(), "restart open");
        writer.write_line("after restart");
    }
    const auto files = log_files(dir);
    TEST_ASSERT(files.size() == 1, "same day = same file");
    TEST_ASSERT(slurp((fs::path(dir) / files[0]).string())
                    == "before restart\nafter restart\n",
                "restart appends without truncation");

    fs::remove_all(dir);
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Retention cleanup: prune only the oldest of this base's files, other-name files untouched ----------

bool test_max_files_cleanup() {
    std::cout << "Running: test_max_files_cleanup..." << std::endl;
    const std::string dir = temp_dir("cleanup");
    std::string today = "20261011";
    {
        logger::ArchiveWriter writer({dir, "collector", 2});
        writer.set_date_provider([&today] { return today; });
        TEST_ASSERT(writer.open(), "open day one");

        // Files under other names (legacy archive name + BI tap name) must be left as-is
        { std::ofstream legacy(fs::path(dir) / "collector.log"); legacy << "legacy\n"; }
        { std::ofstream bi(fs::path(dir) / "bi.log"); bi << "bi\n"; }

        for (const char* d : {"20261012", "20261013", "20261014"}) {
            today = d;
            writer.write_line("line " + today);
        }

        const auto files = log_files(dir);
        TEST_ASSERT(files.size() == 4, "2 kept + 2 foreign-name files");
        TEST_ASSERT(files[0] == "bi.log" && files[1] == "collector.log",
                    "foreign-name files untouched");
        TEST_ASSERT(files[2] == "collector_20261013.log" && files[3] == "collector_20261014.log",
                    "oldest two dated files removed");
    }  // Release the handle before deleting the directory

    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- Retention <=0 = no cleanup ----------

bool test_no_cleanup_when_disabled() {
    std::cout << "Running: test_no_cleanup_when_disabled..." << std::endl;
    const std::string dir = temp_dir("noclean");
    std::string today = "20261012";
    {
        logger::ArchiveWriter writer({dir, "collector", 0});
        writer.set_date_provider([&today] { return today; });
        TEST_ASSERT(writer.open(), "open");
        for (const char* d : {"20261013", "20261014", "20261015", "20261016"}) {
            today = d;
            writer.write_line("line " + today);
        }
        TEST_ASSERT(log_files(dir).size() == 5, "all five files kept");
    }  // Release the handle before deleting the directory

    std::error_code ec;
    fs::remove_all(dir, ec);
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- env parsing: unset/invalid = 30, numeric values pass through ----------

bool test_max_files_from_env() {
    std::cout << "Running: test_max_files_from_env..." << std::endl;
    TEST_ASSERT(logger::max_files_from_env(nullptr) == 30, "null = default 30");
    TEST_ASSERT(logger::max_files_from_env("") == 30, "empty = default 30");
    TEST_ASSERT(logger::max_files_from_env("abc") == 30, "garbage = default 30");
    TEST_ASSERT(logger::max_files_from_env("12") == 12, "number passes through");
    TEST_ASSERT(logger::max_files_from_env("0") == 0, "zero = cleanup off");
    TEST_ASSERT(logger::max_files_from_env("-1") == -1, "negative = cleanup off");
    std::cout << "  PASSED" << std::endl;
    return true;
}

} // namespace

int main() {
    int failed = 0;
    if (!test_open_and_write()) ++failed;
    if (!test_day_rollover()) ++failed;
    if (!test_same_day_restart_appends()) ++failed;
    if (!test_max_files_cleanup()) ++failed;
    if (!test_no_cleanup_when_disabled()) ++failed;
    if (!test_max_files_from_env()) ++failed;
    if (failed == 0) {
        std::cout << "ALL ARCHIVE WRITER TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " archive writer test(s) failed" << std::endl;
    return 1;
}
