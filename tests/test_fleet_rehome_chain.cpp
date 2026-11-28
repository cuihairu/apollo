// Fleet re-home real-process chain acceptance (P3-1: directory owner = Login process;
// after the L19 ownership switch the reporter is the Base host store, replacing the WorldApp slot with
// a StoreHost stand-in):
//   real LoginServer (mirror owner / recovery intake / death subscription, three surfaces) + an independent
//   PlayerStore host (FleetReporter full report) + a test-side machined stand-in
//   (DeathNotifier receives subscriptions / sends death notifications) — all over real UDP loopback, no in-process stub calls.
//
// Assertion sources of truth (aligned with the tooling.md drill contract — logs are not evidence):
//   1. Recovery-phase exclusivity: bindSession is rejected while the intake port is open (gate closed);
//   2. World startup full report (real UDP datagram) → convergence opens the gate (bindSession allowed);
//   3. After anchoring, a refresh report → intake writes to the directory → the mirror consumer (a real DirectoryMirror
//      receiving real Delta/SnapshotReply) projects the full zone/session/gateway identity;
//   4. machined death notification (zone 44) → the directory looks up by zone and enters the keepalive window (Suspended);
//   5. Window-full sweep → entry finalized + SessionDown delta reaches the mirror (mirror row disappears);
//      Rows not matching the zone (probe rows without a zone) are unaffected.

#include "apollo/net/discovery/udp_transport.hpp"
#include "login/login_server.hpp"
#include "player_store/player_store.hpp"
#include "store_host.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace disco = apollo::net::discovery;
namespace session = apollo::game::session;
namespace base = apollo::game::base;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-fleet-rehome-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Polling predicate (10ms tick; the whole chain is asynchronous — reports/intake/sweep each have their own cadence)
template <typename Pred>
void pump_until(Pred&& done, int timeout_ms, const char* tag) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error(std::string("pump_until exceeded: ") + tag);
        }
        std::this_thread::sleep_for(10ms);
    }
}

void fleet_rehome_chain() {
    TemporaryDirectory files;

    // ---- Test-side mirror consumer + machined stand-in (real UDP surface) ----
    disco::UdpFeed mirror_feed;
    require(mirror_feed.open(0, "127.0.0.1"), "mirror feed did not bind");
    session::DirectoryMirror mirror;

    disco::UdpFeed machined_feed;
    require(machined_feed.open(0, "127.0.0.1"), "machined feed did not bind");
    disco::UdpBeaconTransport machined_send;
    require(machined_send.open(), "machined send transport did not open");
    disco::DeathNotifier notifier(machined_send, 1000);

    // ---- Directory owner process: Login (all three surfaces open) ----
    login::LoginConfig login_config;
    login_config.host = "127.0.0.1";
    login_config.directoryEnabled = true;
    // Directory M1 control surface (kernel-assigned port) — Login start() treats listenPort()!=0 as the
    // criterion for successful directory assembly; the test does not call this surface
    login_config.directoryPort = 0;
    login_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    login_config.directoryEpochPath = (files.path / "epoch/online.epoch").string();
    login_config.mirrorHost = "127.0.0.1";
    login_config.mirrorPort = mirror_feed.port();
    login_config.mirrorSnapshotMs = 300;
    login_config.recoveryPort = 45873;  // Opening the surface requires an explicit port (as in the old shell: 0 = off)
    login_config.recoveryExpected = 1;
    login_config.recoveryTimeoutMs = 30000;  // Convergence relies on a real full report, not a timeout backstop
    login_config.machinedPort = machined_feed.port();
    login_config.machinedComponentId = disco::kLoginDirectoryComponentId;
    login_config.suspendWindowTicks = 2;

    login::LoginServer login(login_config);
    login.start();
    require(login.onlineDirectory() != nullptr, "online directory not hosted");
    require(login.recoveryListenPort() != 0, "recovery intake did not listen");
    require(login.deathFeedPort() != 0, "death feed did not listen");

    // Recovery-phase exclusivity (increment ③): bindSession is rejected before convergence — gate closed
    base::SessionBinding probe_binding;
    probe_binding.session_id = 7777;
    probe_binding.gateway_id = 9;
    require(!login.onlineDirectory()->bindSession(777, probe_binding),
            "admission gate did not refuse during recovery");

    // ---- Reporter process: Base (after the L19 ownership switch = Base host store + full
    //      report; the StoreHost stand-in is assembled with the same contract as base main) ----
    player_store::PlayerStoreConfig store_config;
    store_config.host = "127.0.0.1";
    store_config.m1Enabled = true;
    store_config.m1Port = 0;
    store_config.m1SelfName = "base";
    store_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_config.dataDir = (files.path / "players").string();
    store_config.journalPath = (files.path / "journal/persist.log").string();

    StoreHost base(store_config, login.recoveryListenPort(), 11, 44, 400);
    require(base.store->m1_listen_port(), "base store did not listen");

    // Base startup full report (real datagram) → convergence opens the gate. The timeout
    // (30s) is far longer than report arrival; convergence is report-driven, not a timeout backstop
    pump_until([&] {
        return login.onlineDirectory()->bindSession(777, probe_binding);
    }, 10000, "gate open");
    const auto* probe = login.onlineDirectory()->directory().find(777);
    require(probe != nullptr, "gate-open probe row missing");
    require(probe->state == session::PlayerDirectory::EntryState::Online,
            "probe row not Online");

    // ---- Anchor (real host-migration acceptance path adoptPlayer: session binding + home zone) ----
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> roster{
        {9001, 100}, {9002, 101}, {9003, 102}};
    for (const auto [session_id, player_id] : roster) {
        require(base.store->adoptPlayer(player_id, "", session_id, 7, 44),
                "adoptPlayer failed");
    }

    // ---- Refresh report → intake writes to directory → mirror projection (real Delta/Snapshot wire) ----
    auto pump_mirror = [&] {
        std::uint8_t buf[disco::kMaxDatagramSize];
        std::size_t len = 0;
        while (mirror_feed.try_receive(buf, sizeof(buf), len)) {
            mirror.on_datagram(buf, len);
        }
    };
    bool roster_mirrored = false;
    pump_until([&] {
        base.pump();
        pump_mirror();
        roster_mirrored = true;
        for (const auto [session_id, player_id] : roster) {
            const auto* entry = mirror.find(player_id);
            if (entry == nullptr || entry->zone_id != 44 ||
                entry->session_id != session_id || entry->gateway_id != 7 ||
                entry->state != session::PlayerDirectory::EntryState::Online) {
                roster_mirrored = false;
            }
        }
        return roster_mirrored;
    }, 15000, "mirror roster");
    require(mirror.find(100) != nullptr && mirror.find(101) != nullptr &&
                mirror.find(102) != nullptr,
            "mirror projection incomplete");

    // ---- Base reporter exits (real death topology: a dead process stops refreshing its report — subsequent
    // intake no longer revives the entry; intake restore-not-kick revival is precisely the semantics for a live
    // process reporting again, and does not conflict with this death-window beat) ----
    base.stop_reports();

    // ---- machined stand-in: receives subscriptions (real DeathSubscribe wire) → sends death notifications ----
    bool subscribed = false;
    for (int drained = 0; drained < 200 && !subscribed; ++drained) {
        std::uint8_t buf[disco::kWireSize];
        std::string sender_host;
        std::uint16_t sender_port = 0;
        if (!machined_feed.try_receive(buf, sender_host, sender_port)) {
            std::this_thread::sleep_for(10ms);
            continue;
        }
        disco::WirePacket packet;
        require(disco::WirePacket::decode_from(buf, packet),
                "machined feed got undecodable packet");
        if (packet.op != disco::Op::DeathSubscribe) continue;
        // Real-chain check: the subscription callback port = the Login death-packet receive port
        require(packet.service_port == login.deathFeedPort(),
                "death subscribe did not carry login death feed port");
        require(packet.component_id == disco::kLoginDirectoryComponentId,
                "death subscribe did not carry login component id");
        require(notifier.on_subscribe(packet.component_id, packet.service_port,
                                      sender_host, now_ms()),
                "machined stand-in did not register subscriber");
        subscribed = true;
    }
    require(subscribed, "no death subscribe reached machined stand-in");

    disco::MemberId dead;
    dead.component_id = 11;  // World reporter component id
    dead.zone_id = 44;
    require(notifier.notify(dead, disco::DeathKind::TtlExpired, 0),
            "death notify send failed");

    // ---- Death → directory reverse lookup by zone enters the keepalive window (Suspended; no event) ----
    pump_until([&] {
        const auto* entry = login.onlineDirectory()->directory().find(100);
        return entry != nullptr &&
               entry->state == session::PlayerDirectory::EntryState::Suspended;
    }, 8000, "zone suspend");
    for (const auto player_id : {101u, 102u}) {
        const auto* entry = login.onlineDirectory()->directory().find(player_id);
        require(entry != nullptr &&
                    entry->state == session::PlayerDirectory::EntryState::Suspended,
                "zone suspend missed roster row");
    }
    // Rows not matching the zone are unaffected (probe rows have no zone grouping)
    {
        const auto* entry = login.onlineDirectory()->directory().find(777);
        require(entry != nullptr &&
                    entry->state == session::PlayerDirectory::EntryState::Online,
                "probe row wrongly suspended by zone death");
    }

    // ---- Window-full sweep → entry finalized + SessionDown reaches the mirror (mirror row disappears) ----
    pump_until([&] {
        pump_mirror();
        return login.onlineDirectory()->directory().find(100) == nullptr &&
               login.onlineDirectory()->directory().find(101) == nullptr &&
               login.onlineDirectory()->directory().find(102) == nullptr &&
               mirror.find(100) == nullptr && mirror.find(101) == nullptr &&
               mirror.find(102) == nullptr;
    }, 15000, "sweep expiry");
    // Probe row survives (zone death handling stays within bounds)
    require(login.onlineDirectory()->directory().find(777) != nullptr &&
                mirror.find(777) != nullptr,
            "probe row wrongly swept");

    login.stop();
}

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: fleet re-home chain requires POSIX UDP\n";
    return 0;
#else
    try {
        fleet_rehome_chain();
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "Fleet re-home chain passed\n";
    return 0;
#endif
}
