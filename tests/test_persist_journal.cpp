// Write-behind journal behavior tests (P1-4 skeleton validation).
//
// Coverage (persistence.md §5 target model / attribute-sync §8.2 contract):
//   append persists -> quota drain -> snapshot compaction -> crash replay -> seq
//   continuity.

#include "apollo/data/orm/persist_journal.hpp"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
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

std::string make_tmp_path(const char* tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    return (fs::temp_directory_path() /
            ("apollo_journal_test_" + std::string(tag) + "_" + std::to_string(now) + ".log"))
        .string();
}

std::size_t count_lines(const std::string& path) {
    std::ifstream in(path);
    std::size_t n = 0;
    std::string line;
    while (std::getline(in, line)) {
        if (!line.empty()) {
            ++n;
        }
    }
    return n;
}

bool test_append_and_pending() {
    const auto path = make_tmp_path("append");
    {
        apollo::data::journal::PersistJournal journal(path);
        TEST_ASSERT(journal.open(), "open 成功");
        TEST_ASSERT(journal.pending() == 0, "初始空队列");

        for (int i = 0; i < 5; ++i) {
            TEST_ASSERT(journal.append("42", "{\"hp\":" + std::to_string(i) + "}", 1000 + i),
                        "append 落盘");
        }
        TEST_ASSERT(journal.pending() == 5, "pending 计数");
        TEST_ASSERT(count_lines(path) == 5, "文件行数与 append 数一致");
        TEST_ASSERT(journal.next_sequence() == 6, "seq 单调");
    }  // Destroy the resident handle first -- the file cannot be deleted while a
       // Windows handle is alive.

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

bool test_drain_quota_and_compact() {
    const auto path = make_tmp_path("drain");
    {
        apollo::data::journal::PersistJournal journal(path);
        journal.open();
        for (int i = 0; i < 10; ++i) {
            journal.append("p" + std::to_string(i), "{}", i);
        }

        std::vector<std::string> applied;
        const auto n = journal.drain(
            [&](const apollo::data::journal::JournalEntry& e) {
                applied.push_back(e.key);
                return true;
            },
            3);
        TEST_ASSERT(n == 3, "定额出队 3 条");
        TEST_ASSERT(applied.size() == 3 && applied[0] == "p0" && applied[2] == "p2",
                    "保序出队");
        TEST_ASSERT(journal.pending() == 7, "余量 7");
        TEST_ASSERT(count_lines(path) == 7, "快照压薄：已应用 3 条出文件");

        const auto rest = journal.drain(
            [](const apollo::data::journal::JournalEntry&) { return true; }, 100);
        TEST_ASSERT(rest == 7 && journal.pending() == 0, "余量清空");
        TEST_ASSERT(count_lines(path) == 0, "全应用后文件压薄为空");
    }  // Same as above: release the handle before deleting the file.

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

bool test_sink_failure_retains_entry() {
    const auto path = make_tmp_path("fail");
    {
        apollo::data::journal::PersistJournal journal(path);
        journal.open();
        journal.append("a", "{}", 1);
        journal.append("b", "{}", 2);

        const auto n = journal.drain(
            [](const apollo::data::journal::JournalEntry& e) { return e.key != "a"; }, 10);
        TEST_ASSERT(n == 0, "首条失败即停（保序）");
        TEST_ASSERT(journal.pending() == 2, "失败条目保留待重试");
        TEST_ASSERT(count_lines(path) == 2, "文件未压薄");
    }  // Same as above: release the handle before deleting the file.

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

bool test_crash_replay_and_sequence_continuity() {
    const auto path = make_tmp_path("replay");
    {
        apollo::data::journal::PersistJournal journal(path);
        journal.open();
        for (int i = 0; i < 5; ++i) {
            journal.append("42", "{\"n\":" + std::to_string(i) + "}", i);
        }
    }  // The process "crashes": it exits without draining.

    {
        apollo::data::journal::PersistJournal revived(path);
        revived.open();
        TEST_ASSERT(revived.pending() == 5, "重启后队列从文件恢复");

        std::vector<std::uint64_t> seqs;
        const auto n = revived.replay(
            [&](const apollo::data::journal::JournalEntry& e) {
                seqs.push_back(e.sequence);
                return true;
            });
        TEST_ASSERT(n == 5, "回放 5 条");
        TEST_ASSERT(seqs.size() == 5 && seqs[0] == 1 && seqs[4] == 5, "回放保序 seq 连续");
        TEST_ASSERT(revived.next_sequence() == 6, "seq 续接");

        TEST_ASSERT(revived.append("43", "{}", 99), "回放后可继续 append");
        TEST_ASSERT(revived.next_sequence() == 7, "新条目 seq 接续");
    }  // Same as above: release the handle before deleting the file.

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

// Ghost-inode regression: compaction's tmp+rename swaps the inode. If the
// resident handle is not reopened, a post-compaction append silently writes to
// the unlinked file (POSIX) or fails to rewrite (Windows handle lock); the
// drain -> append chain must survive compaction.
bool test_append_survives_compact() {
    const auto path = make_tmp_path("ghost");
    {
        apollo::data::journal::PersistJournal journal(path);
        journal.open();
        TEST_ASSERT(journal.append("a", "{}", 1), "压薄前 append");
        TEST_ASSERT(journal.drain([](const auto&) { return true; }, 10) == 1,
                    "全应用触发压薄");
        TEST_ASSERT(journal.append("b", "{}", 2), "压薄后 append");
        TEST_ASSERT(count_lines(path) == 1, "压薄后文件恰含新条目");

        std::vector<std::string> keys;
        const auto n = journal.replay(
            [&](const apollo::data::journal::JournalEntry& e) {
                keys.push_back(e.key);
                return true;
            });
        TEST_ASSERT(n == 1 && keys.size() == 1 && keys[0] == "b",
                    "压薄后 append 真实落盘（幽灵 inode 防线）");
    }

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

// Concurrency: with multiple writers and one/multiple drainer(s), no entry is
// lost, no seq is duplicated, and the applied order matches the enqueue order
// (PlayerStore save serialization batch -- closed out by the journal's internal
// mutex).
bool test_concurrent_append_and_drain() {
    const auto path = make_tmp_path("conc");
    {
        apollo::data::journal::PersistJournal journal(path);
        TEST_ASSERT(journal.open(), "open 成功");

        constexpr int kPerThread = 40;
        std::atomic<int> appended{0};
        std::mutex appliedMutex;
        std::vector<std::uint64_t> appliedSeqs;
        std::atomic<bool> draining{true};

        auto appender = [&](const char* key) {
            for (int i = 0; i < kPerThread; ++i) {
                if (journal.append(key, "{\"i\":" + std::to_string(i) + "}", i)) {
                    appended.fetch_add(1);
                }
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
            }
        };

        std::thread appenderA(appender, "A");
        std::thread appenderB(appender, "B");
        std::thread drainer([&] {
            while (draining.load()) {
                journal.drain(
                    [&](const apollo::data::journal::JournalEntry& e) {
                        std::lock_guard<std::mutex> lock(appliedMutex);
                        appliedSeqs.push_back(e.sequence);
                        return true;
                    },
                    8);
                std::this_thread::sleep_for(std::chrono::milliseconds(2));
            }
        });

        appenderA.join();
        appenderB.join();
        draining.store(false);
        drainer.join();

        // Final drain
        journal.drain(
            [&](const apollo::data::journal::JournalEntry& e) {
                std::lock_guard<std::mutex> lock(appliedMutex);
                appliedSeqs.push_back(e.sequence);
                return true;
            },
            4 * kPerThread);

        TEST_ASSERT(appended.load() == 2 * kPerThread, "并发 append 全部成功");
        TEST_ASSERT(journal.pending() == 0, "journal 排空");
        TEST_ASSERT(appliedSeqs.size() == 2u * kPerThread, "应用条数 == 追加条数（不丢）");

        // Seq uniqueness (monotonic global allocation under the mutex)
        const std::set<std::uint64_t> uniq(appliedSeqs.begin(), appliedSeqs.end());
        TEST_ASSERT(uniq.size() == appliedSeqs.size(), "seq 无重复");

        // Same-player order preserved during drain: single-key applied order ==
        // enqueue order (thread A's sequence is monotonic).
        std::vector<std::uint64_t> seqCopy;
        {
            std::lock_guard<std::mutex> lock(appliedMutex);
            seqCopy = appliedSeqs;
        }
        TEST_ASSERT(std::is_sorted(seqCopy.begin(), seqCopy.end()),
                    "应用序 == journal 全局序（不乱序）");
    }

    std::error_code ec;
    fs::remove(path, ec);
    return true;
}

// Byte-exact line-format regression: a single line seq|timestamp_ms|key|payload
// plus '\n'; resident-handle switching must not emit extra bytes (the same
// contract is verified with Windows binary mode).
bool test_line_format_regression() {
    const auto path = make_tmp_path("format");
    {
        apollo::data::journal::PersistJournal journal(path);
        journal.open();
        journal.append("42", "{\"hp\":7}", 1000);
    }  // Destructor flushes and closes; then read back byte by byte.

    std::ifstream in(path, std::ios::binary);
    std::ostringstream buf;
    buf << in.rdbuf();
    TEST_ASSERT(buf.str() == "1|1000|42|{\"hp\":7}\n", "行格式逐位（含结尾换行）");

    std::error_code ec;
    fs::remove(path, ec);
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
        {"journal_append_and_pending", test_append_and_pending},
        {"journal_drain_quota_and_compact", test_drain_quota_and_compact},
        {"journal_sink_failure_retains_entry", test_sink_failure_retains_entry},
        {"journal_crash_replay_and_sequence_continuity",
         test_crash_replay_and_sequence_continuity},
        {"journal_append_survives_compact", test_append_survives_compact},
        {"journal_concurrent_append_and_drain", test_concurrent_append_and_drain},
        {"journal_line_format_regression", test_line_format_regression},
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

    std::cout << "PersistJournalTests: " << passed << " passed, " << failed << " failed"
              << std::endl;
    return failed == 0 ? 0 : 1;
}
