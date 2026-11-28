// Structured line format unit tests (P3-3 batch C, logging.md §5.1 adopted
// contract).
//
// Covers:
//   1. Stable key set and order: the six keys ts= level= proc= tick= cat= msg=
//      in a fixed order, ts always numeric;
//   2. LogContext injection: proc at startup / tick per frame, defaults "-" / 0;
//   3. Quoting rules: safe characters unquoted, whitespace/=/control
//      characters/UTF-8 quoted, " \ \n \r \t escaped, empty values as
//      key= -- including the "single-line guarantee" (no raw newlines);
//   4. kv extension section: key sanitization (anything outside
//      [A-Za-z0-9_.] becomes _), values follow the same quoting rules, the
//      section trails last;
//   5. Provenance src=<file>:<line> (when LogRecord carries a file, it comes
//      right before the kv section);
//   6. FileAppender structuredOutput switch: structured lines land in the
//      file, the default human-readable output is untouched;
//   7. the logfmt mini-parser passes the whole line (the parseability contract
//      required by filebeat/fluent-bit-style collectors).

#include "apollo/core/log/file_appender.h"
#include "apollo/core/log/log_level.h"
#include "apollo/core/log/log_record.h"
#include "apollo/core/log/structured.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

#define TEST_ASSERT(cond, msg)                                                               \
    do {                                                                                     \
        if (!(cond)) {                                                                       \
            std::cerr << "FAIL: " << (msg) << " (" << __FILE__ << ":" << __LINE__ << ")"     \
                      << std::endl;                                                          \
            return false;                                                                    \
        }                                                                                    \
    } while (0)

namespace {

using apollo::core::log::FileAppender;
using apollo::core::log::FileAppenderConfig;
using apollo::core::log::LogContext;
using apollo::core::log::LogLevel;
using apollo::core::log::LogRecord;
using apollo::core::log::LogRotationMode;
using apollo::core::log::to_structured_line;

// logfmt mini-parser: extracts a key's value (supports double-quote
// escaping), returns false on a miss.
// It doubles as the "parseability" assertion -- a line that cannot be parsed
// breaks the adopted contract.
bool extractValue(const std::string& line, const std::string& key, std::string& out) {
    std::size_t pos = 0;
    while (pos < line.size()) {
        // Skip whitespace
        while (pos < line.size() && line[pos] == ' ') {
            ++pos;
        }
        if (pos >= line.size()) {
            return false;
        }
        // Read the key up to '='
        std::size_t key_start = pos;
        while (pos < line.size() && line[pos] != '=' && line[pos] != ' ') {
            ++pos;
        }
        if (pos >= line.size() || line[pos] != '=') {
            return false;  // Empty-value keys unimplemented (keys always carry a value in this contract)
        }
        const std::string k = line.substr(key_start, pos - key_start);
        ++pos;  // Skip '='
        // Read the value
        std::string value;
        if (pos < line.size() && line[pos] == '"') {
            ++pos;
            while (pos < line.size()) {
                const char c = line[pos];
                if (c == '\\' && pos + 1 < line.size()) {
                    const char next = line[pos + 1];
                    if (next == 'n') {
                        value.push_back('\n');
                    } else if (next == 'r') {
                        value.push_back('\r');
                    } else if (next == 't') {
                        value.push_back('\t');
                    } else {
                        value.push_back(next);  // Restore escape pairs (quotes and backslashes)
                    }
                    pos += 2;
                    continue;
                }
                if (c == '"') {
                    ++pos;
                    break;
                }
                value.push_back(c);
                ++pos;
            }
        } else {
            const std::size_t value_start = pos;
            while (pos < line.size() && line[pos] != ' ') {
                ++pos;
            }
            value = line.substr(value_start, pos - value_start);
        }
        if (k == key) {
            out = value;
            return true;
        }
    }
    return false;
}

bool allDigits(const std::string& s) {
    if (s.empty()) {
        return false;
    }
    for (char c : s) {
        if (c < '0' || c > '9') {
            return false;
        }
    }
    return true;
}

bool test_basic_key_order() {
    LogContext::set_process("");
    LogContext::set_tick(0);
    const LogRecord r(LogLevel::Info, "hello");
    const std::string line = to_structured_line(r);
    // Stable key order: ts -> level -> proc -> tick -> cat -> msg (prefix asserted key by key)
    TEST_ASSERT(line.rfind("ts=", 0) == 0, "ts 首键");
    std::string v;
    TEST_ASSERT(extractValue(line, "ts", v) && allDigits(v), "ts 恒数字");
    TEST_ASSERT(extractValue(line, "level", v) && v == "INFO", "level 口径");
    TEST_ASSERT(extractValue(line, "proc", v) && v == "-", "proc 缺省 -");
    TEST_ASSERT(extractValue(line, "tick", v) && v == "0", "tick 缺省 0");
    TEST_ASSERT(extractValue(line, "cat", v) && v == "-", "cat 空缺省 -");
    TEST_ASSERT(extractValue(line, "msg", v) && v == "hello", "msg 值");
    // Key-order assertion: ts appears before level, msg always last (when there is no kv section)
    const auto ts_pos = line.find("ts=");
    const auto level_pos = line.find(" level=");
    const auto tick_pos = line.find(" tick=");
    const auto cat_pos = line.find(" cat=");
    const auto msg_pos = line.find(" msg=");
    TEST_ASSERT(ts_pos == 0 && ts_pos < level_pos && level_pos < line.find(" proc=") &&
                    line.find(" proc=") < tick_pos && tick_pos < cat_pos && cat_pos < msg_pos,
                "六键固定序");
    TEST_ASSERT(msg_pos + 5 + v.size() == line.size(), "msg 尾键（无 src/kv）");
    return true;
}

bool test_context_injection() {
    LogContext::set_process("world-7");
    LogContext::set_tick(42);
    const LogRecord r(LogLevel::Warning, "frame");
    const std::string line = to_structured_line(r);
    std::string v;
    TEST_ASSERT(extractValue(line, "proc", v) && v == "world-7", "proc 注入");
    TEST_ASSERT(extractValue(line, "tick", v) && v == "42", "tick 注入");
    TEST_ASSERT(extractValue(line, "level", v) && v == "WARN", "level toString 口径");
    LogContext::set_process("");
    LogContext::set_tick(0);
    return true;
}

bool test_quoting_rules() {
    const std::string raw = to_structured_line(LogRecord(LogLevel::Info, "plain_word"));
    TEST_ASSERT(raw.find("msg=plain_word") != std::string::npos, "安全字符不加引号");

    const std::string spaced = to_structured_line(LogRecord(LogLevel::Info, "hello world"));
    TEST_ASSERT(spaced.find("msg=\"hello world\"") != std::string::npos, "空白进引号");

    const std::string eq = to_structured_line(LogRecord(LogLevel::Info, "a=b"));
    TEST_ASSERT(eq.find("msg=\"a=b\"") != std::string::npos, "'=' 进引号（防键值歧义）");

    const std::string empty = to_structured_line(LogRecord(LogLevel::Info, ""));
    TEST_ASSERT(empty.find("msg=") != std::string::npos, "空值 key= 紧跟");

    std::string v;
    TEST_ASSERT(extractValue(empty, "msg", v) && v.empty(), "空值解析回空串");

    // Escaping: nested quotes and backslashes
    const std::string quoted = to_structured_line(LogRecord(LogLevel::Info, "say \"hi\""));
    TEST_ASSERT(quoted.find("msg=\"say \\\"hi\\\"\"") != std::string::npos, "双引号转义");
    TEST_ASSERT(extractValue(quoted, "msg", v) && v == "say \"hi\"", "解析还原嵌套引号");

    const std::string backslash = to_structured_line(LogRecord(LogLevel::Info, "c:\\path"));
    TEST_ASSERT(backslash.find("msg=\"c:\\\\path\"") != std::string::npos, "反斜杠转义");
    TEST_ASSERT(extractValue(backslash, "msg", v) && v == "c:\\path", "解析还原反斜杠");

    // Single-line guarantee: a newline enters the message -> no raw '\n' in the line
    const std::string multiline = to_structured_line(LogRecord(LogLevel::Error, "line1\nline2"));
    TEST_ASSERT(multiline.find('\n') == std::string::npos, "无裸换行（tail 行式不断裂）");
    TEST_ASSERT(multiline.find("\\n") != std::string::npos, "换行转义为 \\n");
    TEST_ASSERT(extractValue(multiline, "msg", v) && v == "line1\nline2", "解析还原换行");

    // UTF-8 (CJK): quoted and preserved verbatim
    const std::string cjk = to_structured_line(LogRecord(LogLevel::Info, "启动完成"));
    TEST_ASSERT(cjk.find("msg=\"启动完成\"") != std::string::npos, "UTF-8 进引号原样");
    TEST_ASSERT(extractValue(cjk, "msg", v) && v == "启动完成", "解析还原 UTF-8");
    return true;
}

bool test_kv_extension_and_src() {
    LogRecord r(LogLevel::Error, "boom", "root", "path/file.cpp", 42, "fn");
    r.setKv("op", "q");
    r.setKv("bad key!", "v");
    r.setKv("note", "a b");
    const std::string line = to_structured_line(r);

    std::string v;
    TEST_ASSERT(extractValue(line, "src", v) && v == "path/file.cpp:42", "src 溯源首随 msg");
    TEST_ASSERT(extractValue(line, "op", v) && v == "q", "kv 原样键值");
    TEST_ASSERT(extractValue(line, "bad_key_", v) && v == "v", "非法键字符清洗为 _");
    TEST_ASSERT(extractValue(line, "note", v) && v == "a b", "kv 值引号规则同 msg");

    // Key order: src after msg, the kv section trailing
    const auto msg_pos = line.find(" msg=");
    const auto src_pos = line.find(" src=");
    const auto op_pos = line.find(" op=");
    TEST_ASSERT(msg_pos < src_pos && src_pos < op_pos, "msg → src → kv 段序");
    return true;
}

bool test_file_appender_structured_output() {
    namespace fs = std::filesystem;
    const std::string testDir = "test_logs_structured";
    try {
        fs::remove_all(testDir);
    } catch (...) {
    }

    LogContext::set_process("login-1");
    LogContext::set_tick(7);

    std::string structured_path;
    {
        FileAppenderConfig cfg;
        cfg.directory = testDir;
        cfg.baseName = "structured";
        cfg.extension = "log";
        cfg.rotationMode = LogRotationMode::None;
        cfg.structuredOutput = true;
        FileAppender appender(cfg);
        appender.append(LogRecord(LogLevel::Info, "started"));
        structured_path = appender.getConfig().directory + "/" +
                          appender.getConfig().baseName + "." +
                          appender.getConfig().extension;
    }
    // The human-readable path is unaffected (off by default)
    std::string human_path;
    {
        FileAppenderConfig cfg;
        cfg.directory = testDir;
        cfg.baseName = "human";
        cfg.extension = "log";
        cfg.rotationMode = LogRotationMode::None;
        FileAppender appender(cfg);
        appender.append(LogRecord(LogLevel::Info, "started"));
        human_path = appender.getConfig().directory + "/" +
                     appender.getConfig().baseName + "." +
                     appender.getConfig().extension;
    }
    LogContext::set_process("");
    LogContext::set_tick(0);

    auto readFirstLine = [](const std::string& path, std::string& out) -> bool {
        std::ifstream in(path);
        if (!in) {
            return false;
        }
        std::getline(in, out);
        return !out.empty();
    };

    std::string line;
    TEST_ASSERT(readFirstLine(structured_path, line), "结构化文件可读");
    std::string v;
    TEST_ASSERT(extractValue(line, "proc", v) && v == "login-1", "落盘 proc 注入");
    TEST_ASSERT(extractValue(line, "tick", v) && v == "7", "落盘 tick 注入");
    TEST_ASSERT(extractValue(line, "msg", v) && v == "started", "落盘 msg");

    std::string human;
    TEST_ASSERT(readFirstLine(human_path, human), "人读文件可读");
    TEST_ASSERT(human.find("ts=") == std::string::npos, "默认人读格式无结构化键");
    TEST_ASSERT(human.find("started") != std::string::npos, "人读消息在行");

    try {
        fs::remove_all(testDir);
    } catch (...) {
    }
    return true;
}

} // namespace

int main() {
    int passed = 0;
    int failed = 0;

    struct Case {
        const char* name;
        bool (*fn)();
    } cases[] = {
        {"basic_key_order", test_basic_key_order},
        {"context_injection", test_context_injection},
        {"quoting_rules", test_quoting_rules},
        {"kv_extension_and_src", test_kv_extension_and_src},
        {"file_appender_structured_output", test_file_appender_structured_output},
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

    std::cout << "LogStructuredTests: " << passed << " passed, " << failed << " failed"
              << std::endl;
    return failed == 0 ? 0 : 1;
}
