// BI split tap tests (BiTapTests, P3-3 remainder batch).
//
// Coverage (header note in apps/logger/include/logger/bi_tap.hpp; logging.md §5
// collector duties + attribute-sync §8.2 BI bypass):
//   1. cat whitelist filtering + byte-identical raw pass-through (non-whitelisted returns immediately with no state);
//   2. Deterministic sampling: keep 1 of every N hits (first always kept), counters exported/
//      sampled_out reconciled;
//   3. Off by default: empty dir = enabled false, observe writes nothing and holds no state;
//   4. open-failure degradation: dir is a regular file = open false, observe harmless;
//   5. Parsing face: comma-parsed cat whitelist (trim whitespace segments / skip empty segments) + sample rate
//      (unset/empty/bad value/0 maps to 1).
//
// Windows contract (two pitfalls proven in CI): BiTap opens the file in binary mode with no newline translation
// (raw bytes preserved byte-identical on Windows too); after assertions, let the scope end so the handle is
// destroyed before remove_all -- deleting a directory while the handle is alive throws filesystem_error
// (uncaught = fastfail 0xc0000409).

#include "logger/bi_tap.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                           \
    do {                                                                                 \
        if (!(cond)) {                                                                   \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")" \
                      << std::endl;                                                      \
            return false;                                                                \
        }                                                                                \
    } while (0)

namespace {

namespace fs = std::filesystem;

// Unique temp directory per run (caller is responsible for cleanup afterwards)
std::string make_tmp_dir() {
    static int seq = 0;
    const std::string dir = (fs::temp_directory_path() /
                             ("apollo-bi-tap-test-" + std::to_string(++seq)))
                                .string();
    fs::remove_all(dir);
    return dir;
}

std::string slurp(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    std::ostringstream buf;
    buf << in.rdbuf();
    return buf.str();
}

bool test_filter_and_passthrough() {
    const std::string dir = make_tmp_dir();
    {
        apollo::logger::BiTapConfig cfg;
        cfg.dir = dir;
        cfg.cats = {"trace", "script_fault"};
        apollo::logger::BiTap tap(cfg);
        TEST_ASSERT(tap.open() && tap.enabled(), "开启成功");

        const std::string l1 =
            "ts=100 level=INFO proc=cell tick=1 cat=trace msg=span one kv=1";
        const std::string l2 =
            "ts=101 level=ERROR proc=cell tick=1 cat=script_fault msg=boom";
        const std::string l3 =
            "ts=102 level=INFO proc=cell tick=1 cat=other msg=noise";
        tap.observe(l1, "trace");
        tap.observe(l2, "script_fault");
        tap.observe(l3, "other");
        TEST_ASSERT(tap.exported() == 2, "白名单内两行导出");
        TEST_ASSERT(slurp(dir + "/bi.log") == l1 + "\n" + l2 + "\n",
                    "原文透传逐位（含 kv 段）");
    }  // let tap destruct first to close the handle -- a file cannot be deleted while its handle is alive on Windows
    fs::remove_all(dir);
    return true;
}

bool test_sample_denom() {
    const std::string dir = make_tmp_dir();
    {
        apollo::logger::BiTapConfig cfg;
        cfg.dir = dir;
        cfg.cats = {"trace"};
        cfg.sample_rate_denom = 3;  // Keep 1 of every 3 hits
        apollo::logger::BiTap tap(cfg);
        TEST_ASSERT(tap.open(), "开启成功");
        for (int i = 0; i < 5; ++i) {
            tap.observe("ts=" + std::to_string(i) + " cat=trace msg=m" +
                            std::to_string(i),
                        "trace");
        }
        TEST_ASSERT(tap.exported() == 2, "5 中保 2（第 0/3 条）");
        TEST_ASSERT(tap.sampled_out() == 3, "采样弃 3 计数");
        const std::string body = slurp(dir + "/bi.log");
        TEST_ASSERT(body.find("msg=m0") != std::string::npos &&
                        body.find("msg=m3") != std::string::npos,
                    "确定性取模首条恒保");
        TEST_ASSERT(body.find("msg=m1") == std::string::npos,
                    "弃样行不落盘");
    }  // Same as above: release the handle before deleting the directory
    fs::remove_all(dir);
    return true;
}

bool test_disabled_by_default() {
    apollo::logger::BiTap tap(apollo::logger::BiTapConfig{});  // Empty dir = off
    TEST_ASSERT(!tap.open() && !tap.enabled(), "缺省关");
    tap.observe("ts=1 cat=trace msg=x", "trace");  // Returns immediately with no state and does not throw
    TEST_ASSERT(tap.exported() == 0, "关面零导出");
    return true;
}

bool test_open_failure_dir_is_file() {
    const std::string dir = make_tmp_dir();
    const std::string file = dir + "_as_file";
    { std::ofstream f(file); }
    apollo::logger::BiTapConfig cfg;
    cfg.dir = file;  // dir points to a regular file = create_directories fails
    apollo::logger::BiTap tap(cfg);
    TEST_ASSERT(!tap.open(), "open 失败降级");
    tap.observe("ts=1 cat=trace msg=x", "trace");
    TEST_ASSERT(tap.exported() == 0, "失败面零导出不抛");
    fs::remove_all(dir);
    fs::remove(file);
    return true;
}

bool test_parsing_faces() {
    const auto cats = apollo::logger::parse_bi_cats("trace, script_fault ,,x");
    TEST_ASSERT(cats.size() == 3, "空段跳过");
    TEST_ASSERT(cats[0] == "trace" && cats[1] == "script_fault" && cats[2] == "x",
                "段内空白剥离");
    TEST_ASSERT(apollo::logger::parse_bi_cats("").empty(), "空 spec 零白名单");
    TEST_ASSERT(apollo::logger::parse_bi_cats("  ,  ").empty(), "纯空白段全跳");

    TEST_ASSERT(apollo::logger::parse_bi_sample_rate("") == 1, "未设归全采");
    TEST_ASSERT(apollo::logger::parse_bi_sample_rate("10") == 10, "正整数取值");
    TEST_ASSERT(apollo::logger::parse_bi_sample_rate(" 7 ") == 7, "环绕空白剥离");
    TEST_ASSERT(apollo::logger::parse_bi_sample_rate("0") == 1, "0 归全采");
    TEST_ASSERT(apollo::logger::parse_bi_sample_rate("2x") == 1, "坏值归全采");
    return true;
}

}  // namespace

int main() {
    int passed = 0;
    int failed = 0;

    struct Case {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"filter_and_passthrough", test_filter_and_passthrough},
        {"sample_denom", test_sample_denom},
        {"disabled_by_default", test_disabled_by_default},
        {"open_failure_dir_is_file", test_open_failure_dir_is_file},
        {"parsing_faces", test_parsing_faces},
    };

    for (const auto& c : cases) {
        std::cout << "[ RUN  ] " << c.name << std::endl;
        if (c.fn()) {
            std::cout << "[  OK  ] " << c.name << std::endl;
            ++passed;
        } else {
            std::cout << "[ FAIL ] " << c.name << std::endl;
            ++failed;
        }
    }

    std::cout << "BiTapTests: " << passed << " passed, " << failed
              << " failed" << std::endl;
    return failed == 0 ? 0 : 1;
}
