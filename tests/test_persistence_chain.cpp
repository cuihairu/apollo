// Minimal end-to-end persistence chain test (P1-4; P1 exit criterion (4):
// "write to disk -> restart -> read back").
//
// Direct-source-compilation convention (same as player_directory_tests): no
// dependency on the app target, so the unit gate really runs on all three
// platforms. Coverage:
//   1. createPlayer persists -> a fresh DatabaseService (simulated restart)
//      loadPlayer reads back identical;
//   2. loadPlayer miss returns false -- no more out-of-thin-air bootstrap of
//      the "<player_><id>" profile;
//   3. toJson/fromJson symmetry over all fields (playerId/exp int64, x/y/z floats);
//   4. Avatar mark_dirty -> SaveQueue worker persists -> read back (Avatar dirty chain);
//   5. worker failure -> true result reported via callback(false).

#include "apollo/game/base/avatar.hpp"
#include "player_store/database_service.hpp"

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <algorithm>
#include <future>
#include <iostream>
#include <mutex>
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

std::string make_tmp_dir(const char* tag) {
    const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    auto dir = fs::temp_directory_path() /
               ("apollo_chain_test_" + std::string(tag) + "_" + std::to_string(now));
    fs::create_directories(dir);
    return dir.string();
}

player_store::PlayerStoreConfig make_config(const std::string& dir) {
    player_store::PlayerStoreConfig config;
    config.dataDir = dir;
    return config;
}

bool test_write_reload_roundtrip() {
    const auto dir = make_tmp_dir("roundtrip");
    player_store::PlayerData created;
    created.playerId = 1001;
    created.username = "alice";
    created.level = 42;
    created.exp = 9876543210LL;  // int64 value beyond int32 range
    created.hp = 88;
    created.maxHp = 120;
    created.mp = 30;
    created.maxMp = 75;
    created.runtime.x = 12.5f;
    created.runtime.y = -3.25f;
    created.runtime.z = 40.125f;
    created.writeGen = 12;

    {
        player_store::DatabaseService db(make_config(dir));
        TEST_ASSERT(db.initialize(), "initialize 建目录");
        TEST_ASSERT(db.createPlayer(created), "createPlayer 落盘");
    }  // Destruction = the "restart"

    player_store::DatabaseService revived(make_config(dir));
    TEST_ASSERT(revived.initialize(), "重启后 initialize");
    player_store::PlayerData loaded;
    TEST_ASSERT(revived.loadPlayer(1001, loaded), "重启后读回");
    TEST_ASSERT(loaded.username == "alice" && loaded.level == 42, "字段一致");
    TEST_ASSERT(loaded.exp == 9876543210LL, "int64 exp 无截断");
    TEST_ASSERT(loaded.runtime.x == 12.5f && loaded.runtime.y == -3.25f &&
                    loaded.runtime.z == 40.125f,
                "位置浮点对称读回");
    TEST_ASSERT(loaded.writeGen == 12, "写入代次随档案对称读回");

    std::error_code ec;
    fs::remove_all(dir, ec);
    return true;
}

bool test_load_miss_no_bootstrap() {
    const auto dir = make_tmp_dir("nobootstrap");
    player_store::DatabaseService db(make_config(dir));
    TEST_ASSERT(db.initialize(), "initialize");

    player_store::PlayerData out;
    TEST_ASSERT(!db.loadPlayer(424242, out), "未建号 load 失败");
    TEST_ASSERT(out.username != "player_424242", "不从空气长档案（bootstrap 恶龙已废）");

    std::error_code ec;
    fs::remove_all(dir, ec);
    return true;
}

bool test_json_symmetry() {
    player_store::PlayerData in;
    in.playerId = 7;
    in.username = "bob";
    in.level = 9;
    in.exp = 1234567890123LL;
    in.hp = 1;
    in.maxHp = 2;
    in.mp = 3;
    in.maxMp = 4;
    in.runtime.x = 0.5f;
    in.runtime.y = 100.0f;
    in.runtime.z = -7.75f;
    in.homeZoneId = 7;  // L118: home zone persists with the profile

    const auto out = player_store::PlayerData::fromJson(in.toJson());
    TEST_ASSERT(out.playerId == 7, "playerId 对称");
    TEST_ASSERT(out.username == "bob", "username 对称");
    TEST_ASSERT(out.level == 9 && out.hp == 1 && out.maxHp == 2 && out.mp == 3 &&
                    out.maxMp == 4,
                "整数字段对称");
    TEST_ASSERT(out.exp == 1234567890123LL, "exp int64 对称");
    TEST_ASSERT(out.runtime.x == 0.5f && out.runtime.y == 100.0f &&
                    out.runtime.z == -7.75f,
                "x/y/z 对称");
    TEST_ASSERT(out.homeZoneId == 7, "homeZoneId 对称");
    // Legacy profile missing the key -> default 0 (unallocated contract), no
    // crash and no phantom value.
    const auto legacy = player_store::PlayerData::fromJson(R"({"playerId":8})");
    TEST_ASSERT(legacy.homeZoneId == 0, "homeZoneId 缺键缺省 0");
    return true;
}

// Profile-surface robustness (L69 legacy defect fix): the old toJson wrote raw
// strings without escaping -- usernames with quotes/commas produced ambiguous
// profiles, and a username containing an "exp": fragment could even poison field
// parsing. Contract: special characters survive symmetrically; a garbage archive
// (non-JSON) makes loadPlayer fail truthfully rather than silently returning an
// all-default profile (no fake profile overwriting a real one).
bool test_archive_special_char_and_garbage_tolerance() {
    player_store::PlayerData in;
    in.playerId = 77;
    in.username = "a\"b,c\\d,\"exp\":9999,\"x\":\"e\",陈";
    in.level = 5;
    in.exp = 42;
    in.runtime.x = 1.5f;

    const auto out = player_store::PlayerData::fromJson(in.toJson());
    TEST_ASSERT(out.playerId == 77 && out.username == in.username,
                "特殊字符用户名对称（转义后无损）");
    TEST_ASSERT(out.exp == 42, "含 exp 片段的用户名不污染 exp");
    TEST_ASSERT(out.level == 5 && out.runtime.x == 1.5f, "其余字段不受污染");

    // Garbage archive: loadPlayer fails truthfully (no silent default profile).
    const auto dir = make_tmp_dir("garbage");
    player_store::DatabaseService db(make_config(dir));
    TEST_ASSERT(db.initialize(), "initialize");
    {
        std::ofstream bad(dir + "/player_88.json", std::ios::binary);
        bad << "not json at all";
    }
    player_store::PlayerData ghost;
    TEST_ASSERT(!db.loadPlayer(88, ghost), "垃圾档案如实失败");
    TEST_ASSERT(ghost.username.empty(), "失败路径不产出半档");

    std::error_code ec;
    fs::remove_all(dir, ec);
    return true;
}

bool test_avatar_dirty_save_chain() {
    const auto dir = make_tmp_dir("chain");
    const std::string cfg_dir = dir;
    player_store::DatabaseService db(make_config(dir));
    TEST_ASSERT(db.initialize(), "initialize");

    // Create the profile + current archive.
    player_store::PlayerData profile;
    profile.playerId = 55;
    profile.username = "carol";
    profile.level = 7;
    TEST_ASSERT(db.createPlayer(profile), "建号");

    // Avatar dirty -> SaveQueue persists (same-shaped chain as flushDirtyAvatars).
    apollo::game::base::Avatar avatar(55);
    avatar.mark_dirty("test_flush");
    TEST_ASSERT(avatar.needs_save(), "dirty 可观察");

    player_store::SaveQueue queue(1);
    std::atomic<bool> called{false};
    std::atomic<bool> ok{false};
    player_store::SaveTask task;
    task.playerId = 55;
    TEST_ASSERT(db.loadPlayer(55, task.data), "以现档为基线载荷");
    task.callback = [&](bool success) {
        ok = success;
        called = true;
        avatar.clear_dirty();
    };
    queue.set_worker([&db](const player_store::PlayerData& data) { return db.savePlayer(data); });
    queue.start();
    queue.enqueue(task);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!called.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    queue.stop();

    TEST_ASSERT(called.load(), "回调到达");
    TEST_ASSERT(ok.load(), "落盘真结果");
    TEST_ASSERT(!avatar.needs_save(), "回调里 clear_dirty");

    // Read back after restart to verify the end of the chain.
    player_store::DatabaseService revived(make_config(cfg_dir));
    revived.initialize();
    player_store::PlayerData loaded;
    TEST_ASSERT(revived.loadPlayer(55, loaded) && loaded.level == 7, "链路末端读回");

    std::error_code ec;
    fs::remove_all(dir, ec);
    return true;
}

// Same-player task serialization + coalescing (PlayerStore save serialization
// batch): SaveQueue slots by player -- for the same player, the persistence order
// always equals the enqueue order (an old snapshot must never persist after newer
// data), and cross-player parallelism does not break that order; while a task for
// a player is in flight, a new task for the same player is rejected (coalesce skip).
bool test_savequeue_same_player_serial_and_coalesce() {
    // Phase 1: 4 workers + slow persistence -- 20 tasks for one player are
    // interleaved with other players' tasks, and the per-player subsequence must
    // be strictly increasing.
    {
        std::mutex orderMutex;
        std::vector<std::int64_t> player77Order;
        std::atomic<int> executed{0};
        player_store::SaveQueue queue(4);
        queue.set_worker([&](const player_store::PlayerData& data) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));  // Interleaving window
            std::lock_guard<std::mutex> lock(orderMutex);
            if (data.playerId == 77) {
                player77Order.push_back(data.exp);
            }
            executed.fetch_add(1);
            return true;
        });
        queue.start();

        for (int i = 1; i <= 20; ++i) {
            player_store::SaveTask task;
            task.playerId = 77;
            task.data.playerId = 77;
            task.data.exp = i;  // Payload new/old marker
            queue.enqueue(task);
            // Interleave other players (may or may not share the slot) to verify
            // cross-player traffic does not break the same-player order.
            player_store::SaveTask other;
            other.playerId = 100 + (i % 4);
            other.data.playerId = other.playerId;
            other.data.exp = i;
            queue.enqueue(other);
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        queue.stop();  // Exits after draining

        TEST_ASSERT(executed.load() >= 20, "任务被执行");
        TEST_ASSERT(player77Order.size() >= 2, "同玩家样本足够");
        for (std::size_t i = 1; i < player77Order.size(); ++i) {
            TEST_ASSERT(player77Order[i] > player77Order[i - 1],
                        "同玩家落盘序 == 入队序（无旧覆盖新）");
        }
    }

    // Phase 2: deterministic coalescing -- the first task is gated inside the
    // worker (promise gate); while it is in flight, a second task for the same
    // player must be rejected while a different player is unaffected.
    {
        std::promise<void> release;
        auto gate = release.get_future();
        std::atomic<bool> firstStarted{false};
        player_store::SaveQueue queue(2);
        queue.set_worker([&](const player_store::PlayerData&) {
            if (!firstStarted.exchange(true)) {
                gate.wait();  // First task holds the worker
            }
            return true;
        });
        queue.start();

        player_store::SaveTask held;
        held.playerId = 7;
        held.data.playerId = 7;
        TEST_ASSERT(queue.enqueue(held), "首个任务受理");
        while (!firstStarted.load()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        player_store::SaveTask dup;
        dup.playerId = 7;
        dup.data.playerId = 7;
        TEST_ASSERT(!queue.enqueue(dup), "同玩家在途合并跳过（返回 false）");
        player_store::SaveTask other;
        other.playerId = 9;
        other.data.playerId = 9;
        TEST_ASSERT(queue.enqueue(other), "异玩家不受合并影响");
        release.set_value();
        queue.stop();
    }
    return true;
}

// Bounded-queue backpressure (P1 "complete the bounded async save queue for
// database"): once queued + in-flight count reaches capacity, new tasks are
// rejected (full-capacity rejection); the payload is already in the journal
// (write-ahead before enqueue), so rejection loses no data -- the dirty bit / next
// flush picks it up again.
bool test_savequeue_bounded_rejects_overload() {
    std::promise<void> release;
    auto gate = release.get_future();
    std::atomic<bool> firstStarted{false};
    std::mutex writtenMutex;
    std::vector<player_store::PlayerID> written;
    player_store::SaveQueue queue(1, /*maxPending=*/3);  // Single worker + capacity 3
    queue.set_worker([&](const player_store::PlayerData& data) {
        if (!firstStarted.exchange(true)) {
            gate.wait();  // First task holds the in-flight slot
        }
        std::lock_guard<std::mutex> lock(writtenMutex);
        written.push_back(data.playerId);
        return true;
    });
    queue.start();

    player_store::SaveTask first;
    first.playerId = 701;
    first.data.playerId = 701;
    TEST_ASSERT(queue.enqueue(first), "容量内首任务受理");
    while (!firstStarted.load()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }

    player_store::SaveTask second;
    second.playerId = 702;
    second.data.playerId = 702;
    TEST_ASSERT(queue.enqueue(second), "排队 1/3 受理");
    player_store::SaveTask third;
    third.playerId = 703;
    third.data.playerId = 703;
    TEST_ASSERT(queue.enqueue(third), "排队 2/3 受理");

    player_store::SaveTask overflow;
    overflow.playerId = 704;
    overflow.data.playerId = 704;
    TEST_ASSERT(!queue.enqueue(overflow), "排队+在途满载（3/3）拒收");

    release.set_value();
    queue.stop();  // Drain accepted tasks

    std::lock_guard<std::mutex> lock(writtenMutex);
    TEST_ASSERT(written.size() == 3, "恰有容量内 3 任务落盘");
    TEST_ASSERT(std::find(written.begin(), written.end(), 704) == written.end(),
                "被拒任务不落盘");
    return true;
}

bool test_worker_failure_reports_false() {
    const auto dir = make_tmp_dir("fail");
    player_store::DatabaseService db(make_config(dir));
    db.initialize();

    player_store::SaveQueue queue(1);
    queue.set_worker([](const player_store::PlayerData&) { return false; });

    std::atomic<bool> called{false};
    std::atomic<bool> ok{true};
    player_store::SaveTask task;
    task.playerId = 1;
    task.callback = [&](bool success) {
        ok = success;
        called = true;
    };
    queue.start();
    queue.enqueue(task);

    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!called.load() && std::chrono::steady_clock::now() < deadline) {
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    queue.stop();

    TEST_ASSERT(called.load() && !ok.load(), "失败经 callback(false) 上报");

    std::error_code ec;
    fs::remove_all(dir, ec);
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
        {"persistence_write_reload_roundtrip", test_write_reload_roundtrip},
        {"persistence_load_miss_no_bootstrap", test_load_miss_no_bootstrap},
        {"persistence_json_symmetry", test_json_symmetry},
        {"persistence_archive_special_char_and_garbage_tolerance",
         test_archive_special_char_and_garbage_tolerance},
        {"persistence_avatar_dirty_save_chain", test_avatar_dirty_save_chain},
        {"persistence_savequeue_same_player_serial_and_coalesce",
         test_savequeue_same_player_serial_and_coalesce},
        {"persistence_savequeue_bounded_rejects_overload",
         test_savequeue_bounded_rejects_overload},
        {"persistence_worker_failure_reports_false", test_worker_failure_reports_false},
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

    std::cout << "PersistenceChainTests: " << passed << " passed, " << failed << " failed"
              << std::endl;
    return failed == 0 ? 0 : 1;
}
