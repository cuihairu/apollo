// PlayerDirectory behavioral contract unit tests (P1-2, session-and-online-directory).
// Follow the direct-source-compilation convention of avatar_tests: do not depend on
// the GAME_MODULE target, so the unit gate actually runs on all three platforms
// (the CI matrix sets GAME_MODULE=OFF and skips tests attached to game_session).
#include "apollo/game/session/player_directory.hpp"

#include <filesystem>
#include <fstream>
#include <iostream>
#include <random>
#include <string>
#include <vector>

namespace {

using apollo::game::session::PlayerDirectory;
using apollo::game::base::SessionBinding;
using apollo::game::base::WorldAssignment;

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

// Event-collecting sink: records (kind, player, epoch, reason) in order.
struct EventLog {
    struct Row {
        PlayerDirectory::Event::Kind kind;
        std::uint64_t player_id;
        std::uint64_t anchor_epoch;
        std::uint32_t reason;
    };
    std::vector<Row> rows;

    void record(const PlayerDirectory::Event& e) {
        rows.push_back({e.kind, e.player_id, e.anchor_epoch, e.reason});
    }
    void clear() { rows.clear(); }
};

apollo::game::base::SessionBinding makeBinding(std::uint64_t session_id) {
    apollo::game::base::SessionBinding b;
    b.session_id = session_id;
    b.gateway_id = 7;
    b.gateway_addr = "gateway://127.0.0.1:8888";
    b.bind_time_ms = static_cast<std::int64_t>(session_id);
    return b;
}

apollo::game::base::SessionBinding makeBindingWithGateway(std::uint64_t session_id, std::uint32_t gateway_id) {
    apollo::game::base::SessionBinding b = makeBinding(session_id);
    b.gateway_id = gateway_id;
    return b;
}

apollo::game::base::WorldAssignment makeAssignment(std::uint32_t world_id) {
    apollo::game::base::WorldAssignment a;
    a.world_id = world_id;
    a.map_id = 100;
    a.instance_id = 1;
    a.space_id = 1000;
    a.route_version = 1;
    return a;
}

// ---- §1/§2: registration anchor -> entry-level truth + SessionUp ----
bool test_session_up_registers_entry() {
    std::cout << "Running: test_session_up_registers_entry..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    const auto epoch = dir.session_up(1001, makeBinding(9001), makeAssignment(1), 3);
    TEST_ASSERT(epoch == 1, "进程内 epoch 从 1 起单调");
    TEST_ASSERT(dir.size() == 1, "目录条目数 = 1");

    const auto* entry = dir.find(1001);
    TEST_ASSERT(entry != nullptr, "条目可查");
    TEST_ASSERT(entry->state == PlayerDirectory::EntryState::Online, "登记即 Online");
    TEST_ASSERT(entry->anchor_epoch == 1, "条目携带 epoch");
    TEST_ASSERT(entry->binding.session_id == 9001, "条目携带 binding");
    TEST_ASSERT(entry->assignment.world_id == 1, "条目携带 assignment");
    TEST_ASSERT(entry->zone_id == 3, "条目携带 zone");

    TEST_ASSERT(dir.online_ids() == std::vector<std::uint64_t>{1001}, "online_ids 含新条目");
    TEST_ASSERT(dir.suspended_ids().empty(), "无挂机条目");

    TEST_ASSERT(log.rows.size() == 1, "SessionUp 事件恰一条");
    TEST_ASSERT(log.rows[0].kind == PlayerDirectory::Event::Kind::SessionUp, "事件类别 Up");
    TEST_ASSERT(log.rows[0].player_id == 1001 && log.rows[0].anchor_epoch == 1, "事件带身份键");

    // §2 idempotency key: player_id == 0 is rejected with no side effects.
    log.clear();
    TEST_ASSERT(dir.session_up(0, makeBinding(1), {}) == 0, "player_id=0 登记返回 0");
    TEST_ASSERT(dir.size() == 1 && log.rows.empty(), "player_id=0 无副作用无事件");
    return true;
}

// ---- §3: a new login kicks the old one ----
bool test_relogin_kicks_old_session() {
    std::cout << "Running: test_relogin_kicks_old_session..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    const auto first = dir.session_up(1001, makeBinding(9001), makeAssignment(1));
    TEST_ASSERT(first == 1, "首登 epoch=1");

    // Re-login on the same account (hit while Online) -> the old entry is Kicked
    // and the new entry gets a new epoch.
    log.clear();
    const auto second = dir.session_up(1001, makeBinding(9002), makeAssignment(2), 5);
    TEST_ASSERT(second == 2, "新条目分配递增 epoch");
    TEST_ASSERT(dir.size() == 1, "顶号后仍单条目");

    const auto* entry = dir.find(1001);
    TEST_ASSERT(entry != nullptr && entry->binding.session_id == 9002, "新 binding 生效");
    TEST_ASSERT(entry->assignment.world_id == 2 && entry->zone_id == 5, "新 assignment/zone 生效");

    TEST_ASSERT(log.rows.size() == 2, "顶号产 Kicked+Up 两个事件");
    TEST_ASSERT(log.rows[0].kind == PlayerDirectory::Event::Kind::SessionKicked,
                "先 Kicked（旧）");
    TEST_ASSERT(log.rows[0].anchor_epoch == 1, "Kicked 事件携带旧 epoch");
    TEST_ASSERT(log.rows[0].reason == PlayerDirectory::kReasonKickedByRelogin, "原因=顶号");
    TEST_ASSERT(log.rows[1].kind == PlayerDirectory::Event::Kind::SessionUp, "后 Up（新）");
    TEST_ASSERT(log.rows[1].anchor_epoch == 2, "Up 事件携带新 epoch");

    // A Suspended entry can be kicked too (§3 does not depend on old entry state).
    log.clear();
    TEST_ASSERT(dir.mark_suspended(1001, 100, 50), "进保活窗口");
    const auto third = dir.session_up(1001, makeBinding(9003), makeAssignment(3));
    TEST_ASSERT(third == 3 && dir.find(1001)->state == PlayerDirectory::EntryState::Online,
                "挂机中条目同样被顶");

    // Direct evict_for_relogin call: no entry returns 0 and produces no event.
    log.clear();
    TEST_ASSERT(dir.evict_for_relogin(424242) == 0, "无条目顶号返回 0");
    TEST_ASSERT(log.rows.empty(), "无条目顶号无事件");
    return true;
}

// ---- §2/§1: explicit logout ----
bool test_session_down_removes_entry() {
    std::cout << "Running: test_session_down_removes_entry..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    dir.session_up(1001, makeBinding(9001), makeAssignment(1));
    log.clear();

    TEST_ASSERT(!dir.session_down(424242), "未知玩家下线 false");
    TEST_ASSERT(log.rows.empty(), "未知玩家无事件");

    TEST_ASSERT(dir.session_down(1001), "已知玩家下线 true");
    TEST_ASSERT(dir.find(1001) == nullptr && dir.size() == 0, "条目已删");
    TEST_ASSERT(dir.online_ids().empty(), "online 集为空");
    TEST_ASSERT(log.rows.size() == 1 &&
                    log.rows[0].kind == PlayerDirectory::Event::Kind::SessionDown &&
                    log.rows[0].anchor_epoch == 1 &&
                    log.rows[0].reason == PlayerDirectory::kReasonLogout,
                "SessionDown 事件携带 epoch 与登出原因");

    TEST_ASSERT(!dir.session_down(1001), "重复下线 false（set 语义幂等）");
    return true;
}

// ---- §4: disconnect keep-alive window + sweep expiry ----
bool test_suspend_window_and_sweep() {
    std::cout << "Running: test_suspend_window_and_sweep..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    dir.session_up(1001, makeBinding(9001), makeAssignment(1));
    dir.session_up(1002, makeBinding(9002), makeAssignment(1));
    log.clear();

    // Leaving entries do not re-enter the window.
    TEST_ASSERT(dir.begin_leave(1002), "显式登出进 Leaving");
    TEST_ASSERT(!dir.mark_suspended(1002, 0, 50), "Leaving 不进保活窗口");
    TEST_ASSERT(dir.mark_suspended(424242, 0, 50) == false, "未知玩家不进保活窗口");

    TEST_ASSERT(dir.mark_suspended(1001, 100, 50), "Online 进窗口");
    TEST_ASSERT(dir.suspended_ids() == std::vector<std::uint64_t>{1001}, "挂机集含 1001");
    TEST_ASSERT(dir.online_ids().empty(), "online 集空（1001 挂机、1002 Leaving 均不计在线）");

    // A sweep before expiry does not terminate anything.
    TEST_ASSERT(dir.sweep(149) == 0, "窗口内 sweep 无终结");
    TEST_ASSERT(dir.find(1001) != nullptr, "窗口内条目保留");

    // Sweep at expiry: deletes the entry + SessionDown (window expired).
    TEST_ASSERT(dir.sweep(150) == 1, "到期 sweep 终结 1 条");
    TEST_ASSERT(dir.find(1001) == nullptr, "到期条目已删");
    TEST_ASSERT(log.rows.size() == 1 &&
                    log.rows[0].kind == PlayerDirectory::Event::Kind::SessionDown &&
                    log.rows[0].player_id == 1001 &&
                    log.rows[0].reason == PlayerDirectory::kReasonWindowExpired,
                "窗口满终结产 SessionDown(窗口满)");
    return true;
}

// ---- §4/§3-③: resume dual-anchor validation ----
bool test_resume_dual_avatar() {
    std::cout << "Running: test_resume_dual_avatar..." << std::endl;

    PlayerDirectory dir;
    dir.session_up(1001, makeBinding(9001), makeAssignment(1));
    const auto* entry = dir.find(1001);
    const auto epoch = entry->anchor_epoch;
    TEST_ASSERT(epoch == 1, "首登 epoch");

    // Only Suspended entries may resume.
    TEST_ASSERT(!dir.resume(1001, 9001, epoch), "Online 态 resume 拒绝");
    TEST_ASSERT(dir.mark_suspended(1001, 100, 50), "进保活窗口");

    TEST_ASSERT(!dir.resume(424242, 9001, epoch), "未知玩家 resume 拒绝");
    TEST_ASSERT(!dir.resume(1001, 9999, epoch), "旧/错 session_id 拒绝");
    TEST_ASSERT(!dir.resume(1001, 9001, epoch + 10), "错 epoch 拒绝（§3-③ 竞态守卫）");
    TEST_ASSERT(dir.find(1001)->state == PlayerDirectory::EntryState::Suspended,
                "拒绝后仍挂机");

    TEST_ASSERT(dir.resume(1001, 9001, epoch), "双锚匹配 resume 成功");
    TEST_ASSERT(dir.find(1001)->state == PlayerDirectory::EntryState::Online, "回 Online");
    TEST_ASSERT(dir.find(1001)->deadline_tick == 0, "窗口截止清零");
    TEST_ASSERT(dir.suspended_ids().empty() &&
                    dir.online_ids() == std::vector<std::uint64_t>{1001},
                "状态列迁移正确");

    // After a kick, a resume with the old epoch is rejected (§3-③: resurrection
    // of an old session is stopped by the relogin-kick ruling).
    dir.session_up(1001, makeBinding(9002), makeAssignment(2));
    const auto new_epoch = dir.find(1001)->anchor_epoch;
    TEST_ASSERT(new_epoch == 2, "顶号后新 epoch");
    TEST_ASSERT(!dir.resume(1001, 9002, 1), "旧 epoch resume 拒绝");
    TEST_ASSERT(dir.mark_suspended(1001, 200, 50) && dir.resume(1001, 9002, new_epoch),
                "新 epoch resume 成功");
    return true;
}

// ---- §2: reconcile + snapshot reset ----
bool test_reconcile_and_snapshot_reset() {
    std::cout << "Running: test_reconcile_and_snapshot_reset..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    dir.session_up(1001, makeBinding(9001), makeAssignment(1));
    dir.session_up(1002, makeBinding(9002), makeAssignment(1));
    dir.session_up(1003, makeBinding(9003), makeAssignment(1));
    dir.mark_suspended(1003, 0, 50);
    log.clear();

    TEST_ASSERT(dir.reconcile({1001, 1002}), "Online 集比对一致（挂机不算在线）");
    TEST_ASSERT(dir.reconcile({1002, 1001}), "顺序无关");
    TEST_ASSERT(!dir.reconcile({1001}), "目录多出 → 失配");
    TEST_ASSERT(!dir.reconcile({1001, 1002, 424242}), "上报多出 → 失配");

    // Snapshot reset: entries only in the directory are silently deleted (no
    // events) and the number removed is returned. Suspended entries are checked
    // against the snapshot too (424242 has no directory entry -> reported but not
    // present; rebuilding it is deferred to P3, so it is not falsely deleted).
    TEST_ASSERT(dir.snapshot_reset({1001, 1002, 424242}) == 1,
                "挂机条目 1003 不在权威集 → 删除 1");
    TEST_ASSERT(dir.size() == 2 && dir.find(1003) == nullptr && dir.find(424242) == nullptr,
                "多余条目删除、上报独有条目不凭空重建");
    TEST_ASSERT(log.rows.empty(), "快照重置不产事件（§2 与事件层互不兜底）");

    TEST_ASSERT(dir.snapshot_reset({1001, 1002}) == 0, "全集匹配删除 0");
    TEST_ASSERT(dir.snapshot_reset({1001}) == 1, "目录多出 1 条静默删除");
    TEST_ASSERT(dir.find(1001) != nullptr && dir.find(1002) == nullptr,
                "仅权威集内条目保留");
    TEST_ASSERT(dir.reconcile({1001}), "重置后对账一致");
    TEST_ASSERT(log.rows.empty(), "静默删除全程无事件");
    return true;
}

// ---- §1 state machine: Leaving -> explicit logout ----
bool test_begin_leave_lifecycle() {
    std::cout << "Running: test_begin_leave_lifecycle..." << std::endl;

    PlayerDirectory dir;
    dir.session_up(1001, makeBinding(9001), makeAssignment(1));

    TEST_ASSERT(!dir.begin_leave(424242), "未知玩家 begin_leave false");
    TEST_ASSERT(dir.begin_leave(1001), "Online → Leaving");
    TEST_ASSERT(!dir.begin_leave(1001), "Leaving 不重复迁移");
    TEST_ASSERT(!dir.mark_suspended(1001, 0, 50), "Leaving 不回窗口");
    TEST_ASSERT(dir.find(1001)->state == PlayerDirectory::EntryState::Leaving,
                "状态列=Leaving");
    TEST_ASSERT(dir.online_ids().empty(), "Leaving 不计在线");
    TEST_ASSERT(dir.session_down(1001), "Leaving → 显式下线终结");
    TEST_ASSERT(dir.find(1001) == nullptr, "条目删除");
    return true;
}

// ---- §6 dead-row batch reverse-lookup window disposition (G-1 closeout-batch leftover) ----
// When the host process dies, locate rows by zone / gateway via reverse lookup and
// move Online entries into the keep-alive window in batch; only Online entries move,
// no events are emitted, a lookup key of 0 is rejected; window-full entries are
// still terminated by the existing sweep.
bool test_zone_gateway_window_disposition() {
    std::cout << "Running: test_zone_gateway_window_disposition..." << std::endl;

    PlayerDirectory dir;
    EventLog log;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    // 1001 zone2/gw7, 1002 zone2/gw9, 1003 zone3/gw7, 1004 zone2/gw7 (Leaving)
    dir.session_up(1001, makeBinding(9001), makeAssignment(1), 2);
    dir.session_up(1002, makeBindingWithGateway(9002, 9), makeAssignment(1), 2);
    dir.session_up(1003, makeBinding(9003), makeAssignment(1), 3);
    dir.session_up(1004, makeBinding(9004), makeAssignment(1), 2);
    TEST_ASSERT(dir.begin_leave(1004), "1004 显式登出进 Leaving");
    log.clear();

    // Lookup key 0 = undeclared: batch disposition is refused.
    TEST_ASSERT(dir.mark_suspended_by_zone(0, 100, 50) == 0, "zone=0 不批量处置");
    TEST_ASSERT(dir.mark_suspended_by_gateway(0, 100, 50) == 0, "gateway=0 不批量处置");
    TEST_ASSERT(log.rows.empty(), "拒绝路径无事件");

    // Zone row: Online entries in zone2 (1001/1002) enter the window in batch;
    // Leaving (1004) does not re-enter the window; zone3 (1003) is untouched.
    TEST_ASSERT(dir.mark_suspended_by_zone(2, 100, 50) == 2, "zone2 批量处置 2 条");
    TEST_ASSERT(dir.find(1001)->state == PlayerDirectory::EntryState::Suspended,
                "1001 进窗口");
    TEST_ASSERT(dir.find(1001)->deadline_tick == 150, "deadline = now + window");
    TEST_ASSERT(dir.find(1002)->state == PlayerDirectory::EntryState::Suspended,
                "1002 进窗口（zone 反查不问 gateway）");
    TEST_ASSERT(dir.find(1003)->state == PlayerDirectory::EntryState::Online,
                "zone3 条目不受牵连");
    TEST_ASSERT(dir.find(1004)->state == PlayerDirectory::EntryState::Leaving,
                "Leaving 不回窗口");
    TEST_ASSERT(log.rows.empty(), "Suspended 迁移不产事件（§4/§8 口径）");

    // An already-Suspended entry does not get its window reset (same semantics
    // as the per-entry mark_suspended).
    TEST_ASSERT(dir.mark_suspended_by_zone(2, 130, 50) == 0, "已挂机条目不重复处置");
    TEST_ASSERT(dir.find(1001)->deadline_tick == 150, "窗口不因重复处置漂移");

    // Gateway row: the only remaining Online entry on gw7 is zone3's 1003 (1001
    // is already suspended and 1004 is Leaving; both are skipped).
    TEST_ASSERT(dir.mark_suspended_by_gateway(7, 100, 50) == 1, "gw7 批量处置 1 条");
    TEST_ASSERT(dir.find(1003)->state == PlayerDirectory::EntryState::Suspended,
                "1003 进窗口");
    TEST_ASSERT(log.rows.empty(), "全程无事件");

    // Recovery within the window (the §6 Zone row's "rebuild-complete SessionUp
    // re-report" corresponds to the resume surface): resume returns the entry to
    // Online and clears the window, so sweep no longer terminates it.
    TEST_ASSERT(dir.resume(1001, 9001, 1), "窗口内 resume 成功");
    TEST_ASSERT(dir.find(1001)->deadline_tick == 0, "resume 清窗口截止");

    // Window-full sweep termination (existing surface): no termination before
    // expiry; at expiry the entry is deleted + Down (window expired).
    TEST_ASSERT(dir.sweep(149) == 0, "窗口内 sweep 无终结");
    TEST_ASSERT(dir.sweep(150) == 2, "到期 sweep 终结 1002/1003");
    TEST_ASSERT(dir.find(1002) == nullptr && dir.find(1003) == nullptr,
                "到期条目已删");
    TEST_ASSERT(dir.find(1001) != nullptr &&
                    dir.find(1001)->state == PlayerDirectory::EntryState::Online,
                "已恢复条目不受 sweep 牵连");
    TEST_ASSERT(log.rows.size() == 2, "终结恰产 2 条事件");
    for (const auto& row : log.rows) {
        TEST_ASSERT(row.kind == PlayerDirectory::Event::Kind::SessionDown &&
                        row.reason == PlayerDirectory::kReasonWindowExpired,
                    "终结事件 = SessionDown(窗口满)");
    }
    return true;
}

// ---- epoch high-water persistence (backup-revive §9.5 main-plan prerequisite:
// resume after restart without regression) ----

// Temporary high-water file guard: constructor makes a unique path, destructor
// removes leftovers.
struct TempEpochFile {
    std::filesystem::path path;
    TempEpochFile(const std::string& tag) {
        std::random_device rng;
        path = std::filesystem::temp_directory_path()
               / ("apollo-epoch-" + tag + "-"
                  + std::to_string(rng()) + std::to_string(rng()));
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    ~TempEpochFile() {
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    std::string str() const { return path.string(); }
};

// Allocating epochs 1..N before attach -> rebuild the directory at the same path ->
// the next allocation resumes from N+1.
bool test_epoch_store_resume() {
    std::cout << "Running: test_epoch_store_resume..." << std::endl;
    TempEpochFile file("resume");

    std::uint64_t last = 0;
    {
        PlayerDirectory dir;
        dir.set_event_sink([&](const PlayerDirectory::Event& e) { last = e.anchor_epoch; });
        dir.attach_epoch_store(file.str());
        TEST_ASSERT(dir.epoch_store_ok(), "attach 落基线成功（父目录在）");
        TEST_ASSERT(dir.session_up(1001, makeBinding(9001), makeAssignment(1)) == 1,
                    "空文件基线：首登 epoch=1");
        TEST_ASSERT(dir.session_up(1002, makeBinding(9002), makeAssignment(1)) == 2,
                    "第二次分配 epoch=2");
    }
    {
        PlayerDirectory dir;
        dir.set_event_sink([&](const PlayerDirectory::Event& e) { last = e.anchor_epoch; });
        dir.attach_epoch_store(file.str());
        TEST_ASSERT(dir.session_up(1003, makeBinding(9003), makeAssignment(1)) == 3,
                    "重启续起：下一次分配 epoch=3");
    }
    TEST_ASSERT(last == 3, "事件面带续起 epoch");
    return true;
}

// External high-water recovery (max semantics, never regresses) + explicit advance
// (reserved surface for path-2 write handover).
bool test_epoch_store_floor_and_advance() {
    std::cout << "Running: test_epoch_store_floor_and_advance..." << std::endl;
    TempEpochFile file("floor");
    {
        // Manually write a baseline (simulate an externally written high value;
        // the file's semantics = the next value to be allocated).
        std::ofstream out(file.str());
        out << 50;
    }
    PlayerDirectory dir;
    dir.attach_epoch_store(file.str());
    TEST_ASSERT(dir.session_up(1001, makeBinding(9001), makeAssignment(1)) == 50,
                "文件基线 50（下一分配值）→ 首次分配 50（max 不回退）");

    TEST_ASSERT(dir.advance_epoch_to(5) == 51, "推低于现值：不回退（返回=下一分配值 51）");
    TEST_ASSERT(dir.advance_epoch_to(100) == 100, "推高：下一分配值=100");
    TEST_ASSERT(dir.session_up(1002, makeBinding(9002), makeAssignment(1)) == 100,
                "推高后下一次分配恰为 100");
    TEST_ASSERT(dir.session_up(1003, makeBinding(9003), makeAssignment(1)) == 101,
                "再下一次 101 单调");

    // Advance persists: after rebuilding the directory the high-water mark is
    // still at 102 (100/101 already allocated).
    PlayerDirectory dir2;
    dir2.attach_epoch_store(file.str());
    TEST_ASSERT(dir2.advance_epoch_to(0) == 102, "重建读回 102（advance(0) 只读不写）");
    return true;
}

// No attach / unwritable path: allocation behavior unchanged, failure observable
// but non-blocking.
bool test_epoch_store_absent_and_unwritable() {
    std::cout << "Running: test_epoch_store_absent_and_unwritable..." << std::endl;
    {
        // No attach: behavior unchanged (all existing unit tests still pass).
        PlayerDirectory dir;
        TEST_ASSERT(dir.session_up(1001, makeBinding(9001), makeAssignment(1)) == 1,
                    "未 attach：首登 epoch=1");
        TEST_ASSERT(dir.epoch_store_ok(), "未 attach：ok 恒真（无写入尝试）");
    }
    {
        // Parent directory missing: persist failure is observable, allocation
        // proceeds as normal (availability takes priority).
        PlayerDirectory dir;
        dir.attach_epoch_store("/nonexistent-apollo-drill-xyz/epoch");
        TEST_ASSERT(!dir.epoch_store_ok(), "不可写路径：ok 翻 false");
        TEST_ASSERT(dir.session_up(1002, makeBinding(9002), makeAssignment(1)) == 1,
                    "persist 失败不阻塞分配");
        TEST_ASSERT(dir.session_up(1003, makeBinding(9003), makeAssignment(1)) == 2,
                    "内存单调不受影响");
    }
    return true;
}

// ---- Path-2 write handover: moved with epoch advance (backup-revive §9.2 ③④) ----
bool test_moved_epoch_bump() {
    std::cout << "Running: test_moved_epoch_bump..." << std::endl;
    EventLog log;
    PlayerDirectory dir;
    dir.set_event_sink([&log](const PlayerDirectory::Event& e) { log.record(e); });

    const auto epoch = dir.session_up(1001, makeBinding(9001), makeAssignment(1), 3);
    TEST_ASSERT(epoch == 1, "首登 epoch=1");
    log.clear();

    // ③ Write handover: moved with a new epoch -> entry key advances, event carries
    // the new epoch, high-water mark advances with it.
    apollo::game::base::WorldAssignment dest = makeAssignment(2);
    TEST_ASSERT(dir.moved(1001, dest, 41, 5), "迁移带新 epoch 受理");
    auto* entry = dir.find(1001);
    TEST_ASSERT(entry != nullptr && entry->anchor_epoch == 41, "条目 epoch 键推进");
    TEST_ASSERT(entry->assignment.world_id == 2 && entry->zone_id == 5,
                "assignment 与 zone 反查键改指新 zone");
    TEST_ASSERT(log.rows.size() == 1 && log.rows[0].kind == PlayerDirectory::Event::Kind::SessionMoved
                    && log.rows[0].anchor_epoch == 41,
                "SessionMoved 事件带新 epoch");
    TEST_ASSERT(dir.session_up(2002, makeBinding(9002), makeAssignment(1)) == 42,
                "水位随推——后续分配不回退");

    // A late acknowledgement with the old epoch is rejected as invalid (existing
    // dual-anchor ruling over token and epoch).
    TEST_ASSERT(dir.mark_suspended(1001, 200, 50), "进保活窗口");
    TEST_ASSERT(!dir.resume(1001, 9001, 1), "旧 epoch resume 拒绝");
    TEST_ASSERT(dir.resume(1001, 9001, 41), "新 epoch resume 受理");

    // Unknown player / 0 = epoch unchanged (scene-change semantics unchanged).
    TEST_ASSERT(!dir.moved(424242, makeAssignment(3), 77), "未知玩家拒");
    const auto before = dir.find(1001)->anchor_epoch;
    TEST_ASSERT(dir.moved(1001, makeAssignment(3)), "缺省参受理（epoch 不动）");
    TEST_ASSERT(dir.find(1001)->anchor_epoch == before, "缺省参 epoch 键不动");
    return true;
}

} // namespace

int main() {
    int total = 0;
    int passed = 0;

    auto run = [&](bool (*fn)()) {
        total++;
        if (fn()) {
            passed++;
        }
    };

    run(test_session_up_registers_entry);
    run(test_relogin_kicks_old_session);
    run(test_session_down_removes_entry);
    run(test_suspend_window_and_sweep);
    run(test_zone_gateway_window_disposition);
    run(test_resume_dual_avatar);
    run(test_reconcile_and_snapshot_reset);
    run(test_begin_leave_lifecycle);
    run(test_epoch_store_resume);
    run(test_epoch_store_floor_and_advance);
    run(test_epoch_store_absent_and_unwritable);
    run(test_moved_epoch_bump);

    std::cout << "\n=== Summary ===" << std::endl;
    std::cout << "Total: " << total << std::endl;
    std::cout << "Passed: " << passed << std::endl;
    std::cout << "Failed: " << (total - passed) << std::endl;

    return total == passed ? 0 : 1;
}
