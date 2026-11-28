#include "online_directory/online_directory.hpp"
#include "apollo/game/base/world_assignment.hpp"
#include "apollo/game/session/directory_mirror.hpp"
#include "player_store/player_store.hpp"
#include "player_store/migration_wire.hpp"
#include "apollo/net/link/tcp_transport.hpp"

#include <filesystem>
#include <iostream>

namespace {

#define TEST_ASSERT(cond, msg) \
    do { \
        if (!(cond)) { \
            std::cerr << "  FAILED: " << msg << " at line " << __LINE__ << std::endl; \
            return false; \
        } \
    } while (0)

// baseappmgr (scheduling face) directory adjudication and route resolution
// tests.
// Purely in-memory directory operations; no network started.
bool test_baseappmgr_directory_and_route() {
    std::cout << "Running: test_baseappmgr_directory_and_route..." << std::endl;

    online_directory::OnlineDirectory mgr(0); // no start(); directory methods only

    apollo::game::base::SessionBinding binding;
    binding.session_id = 9001;
    binding.gateway_id = 7;
    binding.gateway_addr = "gateway://127.0.0.1:8888";

    TEST_ASSERT(mgr.bindSession(1001, binding), "session bound in directory");

    const auto playerBySession = mgr.findPlayerBySession(9001);
    TEST_ASSERT(playerBySession.has_value(), "player resolved by session");
    TEST_ASSERT(*playerBySession == 1001, "resolved player id matches");

    apollo::game::base::WorldAssignment assignment;
    assignment.world_id = 3;
    assignment.map_id = 100;
    assignment.instance_id = 200;
    assignment.space_id = 300;
    assignment.route_version = 1;

    TEST_ASSERT(mgr.assignWorld(1001, assignment), "world assignment applied");
    TEST_ASSERT(!mgr.assignWorld(0, assignment), "zero player id rejected");

    const auto resolvedAssignment = mgr.resolveWorldAssignment(1001);
    TEST_ASSERT(resolvedAssignment.has_value(), "world assignment resolved");
    TEST_ASSERT(resolvedAssignment->route_version == 1, "route version resolved");
    TEST_ASSERT(resolvedAssignment->instance_id == 200, "instance id resolved");

    // Reverse lookup by session (playerId=0 routes through directory resolution)
    const auto resolvedBySession = mgr.resolveWorldAssignment(0, 9001);
    TEST_ASSERT(resolvedBySession.has_value(), "assignment resolved via session");
    TEST_ASSERT(resolvedBySession->world_id == 3, "world id resolved via session");

    const auto resolvedBinding = mgr.resolveSessionBinding(1001, 9001);
    TEST_ASSERT(resolvedBinding.has_value(), "session binding resolved");
    TEST_ASSERT(resolvedBinding->gateway_addr == "gateway://127.0.0.1:8888", "gateway addr resolved");

    TEST_ASSERT(!mgr.resolveWorldAssignment(9999).has_value(), "unknown player has no assignment");

    TEST_ASSERT(mgr.clearWorldAssignment(1001), "world assignment cleared");
    TEST_ASSERT(!mgr.clearWorldAssignment(1001), "double clear returns false");
    TEST_ASSERT(!mgr.resolveWorldAssignment(1001).has_value(), "assignment removed");

    TEST_ASSERT(mgr.unbindSession(9001), "session unbound");
    TEST_ASSERT(!mgr.findPlayerBySession(9001).has_value(), "session locator cleaned");
    TEST_ASSERT(!mgr.resolveSessionBinding(1001).has_value(), "binding removed");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// Admission gate (P3-1 increment 3: restore-phase exclusivity — while the
// gate is closed, bindSession/assignWorld reject new entries, resuming once
// open; with no gate set, always admitted).
bool test_baseappmgr_admission_gate() {
    std::cout << "Running: test_baseappmgr_admission_gate..." << std::endl;

    online_directory::OnlineDirectory mgr(0);

    apollo::game::base::SessionBinding binding;
    binding.session_id = 9101;
    binding.gateway_id = 7;
    apollo::game::base::WorldAssignment assignment;
    assignment.world_id = 3;

    // No gate: always admitted
    TEST_ASSERT(mgr.bindSession(2001, binding), "no gate: bind admitted");
    TEST_ASSERT(mgr.assignWorld(2001, assignment), "no gate: assign admitted");
    TEST_ASSERT(mgr.unbindSession(9101), "cleanup bind");

    bool open = false;
    mgr.set_admission_gate([&open]() { return open; });

    // Restore-phase exclusivity: new entries rejected
    TEST_ASSERT(!mgr.bindSession(2002, binding), "closed gate: bind rejected");
    TEST_ASSERT(!mgr.assignWorld(2002, assignment), "closed gate: assign rejected");
    TEST_ASSERT(!mgr.findPlayerBySession(9101).has_value(),
                "rejected bind left no locator entry");

    // Converged open: resuming admission
    open = true;
    TEST_ASSERT(mgr.bindSession(2002, binding), "open gate: bind admitted");
    TEST_ASSERT(mgr.assignWorld(2002, assignment), "open gate: assign admitted");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// Update drain gate (backup-revive §8 route 1 gap wiring: drain command →
// apollo::game::base::WorldAssignment placement assignment skips processes
// inside the update window): while drain is set, bindSession/assignWorld
// reject new entries, resuming once cleared; shares gate semantics with the
// restore-phase admission gate (§9.6), but drain does not block queries.
bool test_baseappmgr_update_drain() {
    std::cout << "Running: test_baseappmgr_update_drain..." << std::endl;

    online_directory::OnlineDirectory mgr(0);

    apollo::game::base::SessionBinding binding;
    binding.session_id = 9201;
    binding.gateway_id = 7;
    apollo::game::base::WorldAssignment assignment;
    assignment.world_id = 3;

    // Before drain: always admitted
    TEST_ASSERT(!mgr.drain_active(), "drain flag starts off");
    TEST_ASSERT(mgr.bindSession(3001, binding), "before drain: bind admitted");
    TEST_ASSERT(mgr.assignWorld(3001, assignment), "before drain: assign admitted");

    // Drain set: new placements/new bindings rejected (a formation inside the
    // update window takes no new players)
    mgr.set_drain(true);
    TEST_ASSERT(mgr.drain_active(), "drain flag on");
    binding.session_id = 9202;
    TEST_ASSERT(!mgr.bindSession(3002, binding), "drain on: bind rejected");
    TEST_ASSERT(!mgr.assignWorld(3002, assignment), "drain on: assign rejected");
    TEST_ASSERT(!mgr.findPlayerBySession(9202).has_value(),
                "rejected bind left no locator entry");

    // Drain cleared: resuming admission (existing entries unaffected by drain)
    mgr.set_drain(false);
    TEST_ASSERT(!mgr.drain_active(), "drain flag off");
    TEST_ASSERT(mgr.bindSession(3002, binding), "drain off: bind admitted");
    TEST_ASSERT(mgr.assignWorld(3002, assignment), "drain off: assign admitted");
    TEST_ASSERT(mgr.findPlayerBySession(9201).has_value(),
                "existing session survives drain window");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// §6 dead-row window disposition passthrough (leftover from the G-1 close-out
// batch): process shell → bulk directory reverse lookup + window-full sweep.
// Data flows via intake (restore-not-kick face, increment 3).
bool test_baseappmgr_window_disposition_passthrough() {
    std::cout << "Running: test_baseappmgr_window_disposition_passthrough..."
              << std::endl;

    online_directory::OnlineDirectory mgr(0);

    namespace session = apollo::game::session;
namespace base = apollo::game::base;
    std::vector<session::MirrorEntry> report;
    for (const std::uint64_t pid : {3001ULL, 3002ULL, 3003ULL}) {
        session::MirrorEntry e;
        e.player_id = pid;
        e.session_id = 9000 + pid;
        e.gateway_id = 7;
        e.zone_id = 2;
        e.state = session::PlayerDirectory::EntryState::Online;
        report.push_back(e);
    }
    {
        session::MirrorEntry e;
        e.player_id = 3004;
        e.session_id = 9004;
        e.gateway_id = 9;
        e.zone_id = 3;
        e.state = session::PlayerDirectory::EntryState::Online;
        report.push_back(e);
    }
    TEST_ASSERT(mgr.intake_directory_full_report(report) == 4, "intake 4 条");
    TEST_ASSERT(mgr.directory().size() == 4, "目录 4 条目");

    // Zone-row reverse lookup: zone2 → 3 entries enter the window; lookup key
    // 0 rejected
    TEST_ASSERT(mgr.suspend_zone_sessions(2, 100, 50) == 3, "zone2 挂起 3 条");
    TEST_ASSERT(mgr.suspend_zone_sessions(0, 100, 50) == 0, "zone=0 不处置");
    TEST_ASSERT(mgr.directory().find(3001)->state ==
                    session::PlayerDirectory::EntryState::Suspended,
                "3001 挂起");
    TEST_ASSERT(mgr.directory().find(3004)->state ==
                    session::PlayerDirectory::EntryState::Online,
                "zone3 条目不受牵连");

    // Gateway-row reverse lookup: gw9 → 3004 enters the window
    TEST_ASSERT(mgr.suspend_gateway_sessions(9, 100, 50) == 1, "gw9 挂起 1 条");
    TEST_ASSERT(mgr.suspend_gateway_sessions(0, 100, 50) == 0, "gateway=0 不处置");

    // Window-full sweep: before expiry nothing is finalized; at expiry all 4
    // are finalized (the resume-face 1001 case is already covered by the
    // player_directory contract unit tests)
    TEST_ASSERT(mgr.sweep_suspended(149) == 0, "窗口内 sweep 无终结");
    TEST_ASSERT(mgr.sweep_suspended(150) == 4, "到期 sweep 终结 4 条");
    TEST_ASSERT(mgr.directory().size() == 0, "目录清空");
    TEST_ASSERT(mgr.sweep_suspended(151) == 0, "空目录 sweep 幂等");

    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---- Player migration orchestration real chain (P0-2 route 2 (1)(3)(4);
// two zones with real M1 faces + mgr orchestration).
// The Windows stub tree lacks M1 faces — guard skips it (same as the
// base_avatar real-chain group).
#if !defined(_WIN32)
bool test_baseappmgr_migrate_player() {
    std::cout << "Running: test_baseappmgr_migrate_player..." << std::endl;
    namespace migration = player_store::migration;
    namespace protocol = apollo::protocol;
    namespace session = apollo::game::session;
namespace base = apollo::game::base;

    // Isolated data-directory guard
    struct Dir {
        std::string path;
        explicit Dir(std::string p) : path(std::move(p)) {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
            std::filesystem::create_directories(path);
        }
        ~Dir() {
            std::error_code ec;
            std::filesystem::remove_all(path, ec);
        }
    } oldDir("baseappmgr_mig_old_data"), newDir("baseappmgr_mig_new_data");

    // Idle port probe (bind two ports while alive, close immediately after)
    std::uint16_t srcM1 = 0, dstM1 = 0;
    {
        apollo::net::link::TcpListener a, b;
        TEST_ASSERT(a.start("127.0.0.1", 0) && b.start("127.0.0.1", 0),
                    "port probes bind");
        srcM1 = a.port();
        dstM1 = b.port();
    }

    auto zoneCfg = [](const std::string& dir, std::uint16_t m1port) {
        player_store::PlayerStoreConfig cfg;
        cfg.workerThreads = 1;
        cfg.autoSaveIntervalMs = 10;
        cfg.host = "127.0.0.1";
        cfg.port = 39107;  // old REP face retired, placeholder port
        cfg.dataDir = dir + "/players";
        cfg.journalPath = dir + "/journal/persist.log";
        cfg.m1Port = m1port;
        cfg.m1RouteJson = APOLLO_BASEAPP_CONTRACT_ROUTE_JSON;
        std::filesystem::create_directories(cfg.dataDir);
        std::filesystem::create_directories(dir + "/journal");
        return cfg;
    };

    // Old zone: seed + activate (dirty anchor — (1) freeze drains the segment
    // first, then (2) the snapshot flushes)
    player_store::PlayerStoreConfig oldCfg = zoneCfg(oldDir.path, srcM1);
    {
        player_store::PlayerData seed;
        seed.playerId = 42;
        seed.username = "orchestrated";
        seed.level = 6;
        player_store::DatabaseService seeder(oldCfg);
        TEST_ASSERT(seeder.savePlayer(seed), "old zone seed written");
    }
    player_store::PlayerStore oldZone(oldCfg);
    oldZone.start();
    TEST_ASSERT(oldZone.m1_listen_port() == srcM1, "old zone m1 face up");
    {
        auto avatar = oldZone.activatePlayer(42);
        TEST_ASSERT(avatar != nullptr, "old zone avatar activated");
        base::SessionBinding binding;
        binding.session_id = 777;
        binding.gateway_id = 3;
        TEST_ASSERT(oldZone.bindSession(42, binding), "old zone session bound");
        oldZone.findAvatar(42)->set_home_zone_id(2);
        oldZone.findAvatar(42)->mark_dirty("migrate_drill");
    }

    // New zone: starts empty (accepts 937 + pulls 935/936 in place)
    player_store::PlayerStoreConfig newCfg = zoneCfg(newDir.path, dstM1);
    player_store::PlayerStore newZone(newCfg);
    newZone.start();
    TEST_ASSERT(newZone.m1_listen_port() == dstM1, "new zone m1 face up");

    // mgr: entry (epoch=1, zone=0) + snapshot-publish capture stub (the dial
    // face uses the same in-domain contract route table — the route json
    // stored by set_m1_face)
    online_directory::OnlineDirectory mgr(0);
    mgr.set_m1_face(0, APOLLO_BASEAPP_CONTRACT_ROUTE_JSON);
    std::atomic<int> snapshotCalls{0};
    auto publisher = std::make_shared<session::DirectoryPublisher>(
        [&snapshotCalls](const std::uint8_t*, std::size_t) {
            ++snapshotCalls;
            return true;
        });
    mgr.set_snapshot_publisher(publisher);
    {
        base::SessionBinding binding;
        binding.session_id = 777;
        binding.gateway_id = 3;
        TEST_ASSERT(mgr.bindSession(42, binding), "mgr entry registered");
        base::WorldAssignment assignment;
        assignment.world_id = 1;
        assignment.route_version = 1;
        TEST_ASSERT(mgr.assignWorld(42, assignment), "mgr assignment set");
    }
    TEST_ASSERT(mgr.directory().find(42)->anchor_epoch == 1, "entry epoch 1");

    // Orchestration: (1) 933 → (3) 937 (new zone pulls in place) →
    // (4) rehome + push immediately
    const auto res = mgr.migratePlayer(42, "127.0.0.1", srcM1,
                                       "127.0.0.1", dstM1, 5);
    TEST_ASSERT(res.ok, std::string("migration ok: ") + res.error_message);
    TEST_ASSERT(res.new_epoch == 2, "epoch bumped old+1");
    TEST_ASSERT(res.freeze_ms >= 0 && res.handoff_ms >= res.freeze_ms
                    && res.total_ms >= res.handoff_ms,
                "step timings monotonic");
    TEST_ASSERT(snapshotCalls.load() >= 1, "snapshot pushed immediately (§9.2-4)");

    // Old side: stays in Transferring ((5) old-process removal exits with the
    // drain — batch-noted boundary)
    {
        auto avatar = oldZone.findAvatar(42);
        TEST_ASSERT(avatar != nullptr
                        && avatar->state() == base::AvatarState::Transferring,
                    "old side stays Transferring");
        TEST_ASSERT(!avatar->needs_save(), "old side journal drained");
    }
    // New side: authority handover effective (Online + binding + home zone +
    // profile flushed to disk)
    {
        auto avatar = newZone.findAvatar(42);
        TEST_ASSERT(avatar != nullptr
                        && avatar->state() == base::AvatarState::Online,
                    "new side avatar online");
        TEST_ASSERT(avatar->session_binding().session_id == 777
                        && avatar->home_zone_id() == 2,
                    "binding and home zone restored");
        player_store::PlayerData migrated;
        player_store::DatabaseService reader(newCfg);
        TEST_ASSERT(reader.loadPlayer(42, migrated) && migrated.level == 6,
                    "flushed profile landed");
    }
    // Directory: rehomed + epoch key advanced (rejection of stale-epoch
    // acknowledgments is covered by the test_moved_epoch_bump directory unit
    // test — mgr has no resume passthrough; dual-anchor adjudication is on the
    // zone side)
    {
        const auto* entry = mgr.directory().find(42);
        TEST_ASSERT(entry != nullptr && entry->zone_id == 5
                        && entry->anchor_epoch == 2,
                    "directory rehomed with new epoch");
    }
    // Precondition rejections: unknown player / zone=0
    TEST_ASSERT(!mgr.migratePlayer(999, "127.0.0.1", srcM1,
                                   "127.0.0.1", dstM1, 5).ok,
                "unknown player rejected");
    TEST_ASSERT(!mgr.migratePlayer(42, "127.0.0.1", srcM1,
                                   "127.0.0.1", dstM1, 0).ok,
                "target zone 0 rejected");

    // Orchestration command entry (942→943 dispatch route; same frame shape
    // as fleetctl):
    // unknown player enters via 942 → exits via 943 (ok=false + error
    // passthrough, request_id echoed);
    // bad frame (truncated body) → ErrorMessage per the same-family convention
    {
        migration::MigrateRequest req{8801, 999, "127.0.0.1", srcM1,
                                      "127.0.0.1", dstM1, 5};
        auto reply = mgr.dispatchRequest(migration::encodeFrame(req));
        migration::MigrateReply out;
        protocol::SessionID session = 0;
        TEST_ASSERT(migration::decodeFrame(reply, out, session) && !out.ok
                        && out.request_id == 8801 && out.player_id == 999
                        && !out.error_message.empty(),
                    "942 dispatch answers 943 rejection with echoed request id");
    }
    {
        auto frame = migration::encodeFrame(migration::MigrateRequest{
            8802, 42, "127.0.0.1", srcM1, "127.0.0.1", dstM1, 5});
        frame.resize(frame.size() - 3);  // truncate body
        auto reply = mgr.dispatchRequest(frame);
        auto header = protocol::MessageCodec::parseHeader(reply);
        TEST_ASSERT(header.type
                        == static_cast<uint16_t>(protocol::MessageType::ERROR),
                    "truncated migrate request answered with error frame");
    }

    oldZone.stop();
    newZone.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}
#endif // !_WIN32

} // namespace

int main() {
    std::cout << "=== Apollo OnlineDirectory Test Suite ===" << std::endl;

    int total = 0;
    int passed = 0;

    auto run = [&](bool (*fn)()) {
        total++;
        if (fn()) {
            passed++;
        }
    };

    run(test_baseappmgr_directory_and_route);
    run(test_baseappmgr_admission_gate);
    run(test_baseappmgr_update_drain);
    run(test_baseappmgr_window_disposition_passthrough);
#if !defined(_WIN32)
    run(test_baseappmgr_migrate_player);
#endif

    std::cout << "\n=== Summary ===" << std::endl;
    std::cout << "Total: " << total << std::endl;
    std::cout << "Passed: " << passed << std::endl;
    std::cout << "Failed: " << (total - passed) << std::endl;

    return total == passed ? 0 : 1;
}
