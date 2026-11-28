// PlayerDirectory cross-thread concurrency regression (audit P0#1 fix,
// 2026-11-12). Previously the M1 pump thread (bindSession/assignWorld ->
// session_up/moved) and the login fleetLoop thread (sweep/suspend) mutated
// the same entries_ concurrently without a lock -> iterator invalidation/UAF.
// Fix: PlayerDirectory's internal recursive_mutex serializes every public
// entry point. This test: two threads concurrently mix writes
// (session_up/evict/session_down) and reads (find/online_ids/size/sweep),
// stress for 2s without crashing, then check entry-truth consistency.
#include "apollo/game/session/player_directory.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <iostream>
#include <thread>
#include <vector>

namespace {

using apollo::game::session::PlayerDirectory;
using apollo::game::base::SessionBinding;
using apollo::game::base::WorldAssignment;

apollo::game::base::SessionBinding makeBinding(std::uint64_t session_id) {
    apollo::game::base::SessionBinding b;
    b.session_id = session_id;
    b.gateway_id = 7;
    b.gateway_addr = "gateway://127.0.0.1:8888";
    b.bind_time_ms = static_cast<std::int64_t>(session_id);
    b.session_version = session_id;  // L116 binding generation domain (distinct values)
    return b;
}

apollo::game::base::WorldAssignment makeAssignment(std::uint64_t world_id) {
    apollo::game::base::WorldAssignment a;
    a.world_id = static_cast<std::uint32_t>(world_id);
    a.map_id = 100;
    a.instance_id = 1;
    a.space_id = 1000;
    a.route_version = 1;
    // L116/L117 new domains: cell / simulation epoch / topology version with
    // distinct values enter the concurrent write face
    a.cell_id = world_id * 10;
    a.simulation_epoch = world_id * 100;
    a.topology_version = world_id * 1000;
    a.write_gen = world_id * 10000;  // L118 ownership domain (profile write
                                     // authority generation), distinct value
    return a;
}

// Concurrent stress test: the writer thread keeps session_up/evict/
// session_down on a random player set, the reader thread keeps find/
// online_ids/size/sweep. A crash or deadlock fails the test.
bool test_concurrent_read_write() {
    PlayerDirectory dir;
    constexpr std::uint64_t kPlayers = 64;
    constexpr auto kDuration = std::chrono::seconds(2);

    std::atomic<bool> stop{false};
    std::atomic<bool> writer_error{false};
    std::atomic<bool> reader_error{false};

    std::thread writer([&]() {
        std::uint64_t seq = 1000;
        while (!stop.load()) {
            for (std::uint64_t p = 1; p <= kPlayers; ++p) {
                const auto id = p + (seq % 3) * 100;  // 3 staggered windows
                dir.session_up(id, makeBinding(seq++), makeAssignment(id));
                if (seq % 5 == 0) {
                    dir.evict_for_relogin(id);
                }
                if (seq % 7 == 0) {
                    dir.session_down(id);
                }
                dir.moved(id, makeAssignment(id + 1));
            }
        }
    });

    std::thread reader([&]() {
        std::uint64_t tick = 0;
        while (!stop.load()) {
            // Read-face traversal under concurrency (before the fix: the
            // writer's erase invalidated/dangled iterators). Note that find
            // hits are not treated as errors: the writer may legitimately
            // delete a player between the online_ids read and find, so a
            // find-miss is a legal interleaving. Regression signal = no
            // crash and no deadlock.
            const auto online = dir.online_ids();
            for (const auto id : online) {
                (void)dir.find(id);
            }
            (void)dir.size();
            dir.sweep(tick++);  // sweep runs concurrently with writes (old path)
        }
    });

    std::this_thread::sleep_for(kDuration);
    stop = true;
    writer.join();
    reader.join();

    if (writer_error.load() || reader_error.load()) {
        return false;
    }
    // Post-stress truth consistency: every online_ids member has a find hit
    // and is in the Online state
    for (const auto id : dir.online_ids()) {
        const auto* entry = dir.find(id);
        if (entry == nullptr ||
            entry->state != PlayerDirectory::EntryState::Online) {
            return false;
        }
    }
    return true;
}

// Semantics-preservation regression: locking does not change behavior -- the
// takeover/window/migration single-thread faces all remain (core assertions
// extracted).
bool test_semantics_preserved() {
    PlayerDirectory dir;
    const auto epoch = dir.session_up(42, makeBinding(9001), makeAssignment(1), 3);
    if (epoch != 1 || dir.size() != 1) {
        return false;
    }
    if (!dir.mark_suspended(42, 100, 50)) {
        return false;
    }
    const auto* entry = dir.find(42);
    if (entry == nullptr || entry->state != PlayerDirectory::EntryState::Suspended) {
        return false;
    }
    if (!dir.resume(42, 9001, 1)) {
        return false;
    }
    if (!dir.moved(42, makeAssignment(2))) {
        return false;
    }
    if (!dir.begin_leave(42)) {
        return false;
    }
    if (!dir.session_down(42, PlayerDirectory::kReasonLogout) || dir.size() != 0) {
        return false;
    }
    // Takeover: new displaces old and produces Kicked (player 42 consumed
    // epoch 1, player 7 gets epoch 2)
    const auto epoch7 = dir.session_up(7, makeBinding(1), makeAssignment(1));
    if (epoch7 != 2) {
        return false;
    }
    const auto old_epoch = dir.evict_for_relogin(7);
    if (old_epoch != epoch7) {
        return false;
    }
    return true;
}

// L118 concurrent-face new-domain test: two writer threads race on the same
// player set (session_up takeover creates a new entry -> moved advances the
// domain values using the anchor epoch), with domain values taken as fixed
// multiples of the epoch -- after convergence, verify entry-by-entry that the
// anchor and all five domain values come from the same write round
// (route/cell/sim_epoch/topology/write_gen paired; the ownership and
// simulation domains advance together in the same round). A late moved being
// invalidated by the watermark is a legal interleaving (the peer's takeover
// already advanced the entry), not a failure; terminal invariant: an entry's
// epoch may only pair with the last successfully committed domain-value
// combination -- torn or cross-round pairing is red. session_version travels
// stably with the binding.
bool test_domain_fields_no_tear() {
    PlayerDirectory dir;
    constexpr std::uint64_t kPlayers = 24;
    constexpr std::uint64_t kRounds = 2000;
    constexpr std::uint64_t kZone = 5;

    std::atomic<bool> ok{true};
    auto paired = [](std::uint64_t epoch) {
        apollo::game::base::WorldAssignment a;
        a.world_id = 1;
        a.route_version = epoch;
        a.cell_id = epoch * 10;
        a.simulation_epoch = epoch * 100;
        a.topology_version = epoch * 1000;
        a.write_gen = epoch * 10000;  // L118 ownership-domain pairing
        return a;
    };

    auto writer = [&]() {
        for (std::uint64_t r = 0; r < kRounds && ok.load(); ++r) {
            for (std::uint64_t p = 1; p <= kPlayers; ++p) {
                const auto id = p;
                apollo::game::base::WorldAssignment fresh;  // domains undeclared (0) at
                                                            // up; paired by moved
                fresh.world_id = 1;
                const auto epoch = dir.session_up(id, makeBinding(id), fresh, kZone);
                if (epoch == 0) {
                    ok = false;
                    return;
                }
                (void)dir.moved(id, paired(epoch), epoch, kZone);  // late invalidation is legal
            }
        }
    };

    std::thread w1([&]() { writer(); });
    std::thread w2([&]() { writer(); });
    w1.join();
    w2.join();
    if (!ok.load()) {
        return false;
    }
    for (std::uint64_t p = 1; p <= kPlayers; ++p) {
        const auto* entry = dir.find(p);
        if (entry == nullptr || entry->state != PlayerDirectory::EntryState::Online) {
            return false;
        }
        const auto epoch = entry->anchor_epoch;
        const auto& a = entry->assignment;
        if (entry->binding.session_version != p) {
            return false;
        }
        if (a.route_version != epoch || a.cell_id != epoch * 10 ||
            a.simulation_epoch != epoch * 100 ||
            a.topology_version != epoch * 1000 ||
            a.write_gen != epoch * 10000) {
            return false;
        }
        if (entry->zone_id != kZone) {
            return false;
        }
    }
    return true;
}

} // namespace

int main() {
    struct Named {
        const char* name;
        bool (*fn)();
    };
    const Named tests[] = {
        {"concurrent_read_write", test_concurrent_read_write},
        {"semantics_preserved", test_semantics_preserved},
        {"domain_fields_no_tear", test_domain_fields_no_tear},
    };

    for (const auto& t : tests) {
        std::cout << "Running test_" << t.name << "... ";
        if (t.fn()) {
            std::cout << "PASSED" << std::endl;
        } else {
            std::cout << "FAILED" << std::endl;
            std::cerr << "player_directory_concurrency_tests failed" << std::endl;
            return 1;
        }
    }

    std::cout << "player_directory_concurrency_tests passed" << std::endl;
    return 0;
}
