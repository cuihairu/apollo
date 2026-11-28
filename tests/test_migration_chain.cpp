// Cross-World migration real-process chain acceptance (P3-5; backup-revive §9.2
// wired-step section): a real LoginServer (directory owner + 942 migration
// orchestration intake face) plus two independent Base hosts (source zone 2 /
// target zone 5; StoreHost stand-in = store M1 face + full re-report face — the
// slot formerly held by WorldApp after the L19 profile-ownership switch; the
// 933/935/936/937 migration wires are really dialed). The migration command
// goes through the real dispatchRequest intake face (same handler as fleetctl
// 942), not an in-process direct call to the orchestration function.
//
// Assertion surface (each verified separately; logs are not evidence):
//   1. Source freeze: after migration the source anchor stays Transferring
//      (step ⑤ unwired form — old side stays put, writes caught by the
//      backstop; the honest boundary of §9.9-2);
//   2. Export/target confirmation: target anchor activated (original home zone
//      retained, session/gateway dual anchors restored) + target persisted
//      profile fields match the source (real 935/936 snapshot pull);
//   3. Route switch: directory re-pointed (zone 2→5, authoritative epoch +1)
//      plus SessionMoved delta and ④ immediate-push snapshot reaching the
//      mirror consumer;
//   4. Report refresh must not roll back the re-point: after the target's
//      periodic full re-report intake the zone is still 5 — both conditions
//      are required: report entry zone = hosting zone (not the original home
//      zone) and the frozen source anchor (Transferring) is out of the source
//      registered set, so it no longer reports as source zone and rolls back ④;
//   5. Failure recovery: unreachable source = clean rejection (directory
//      unchanged); unreachable target (freeze already in effect) = honest
//      failure, source stays Transferring (the §9.2 form where rollback is
//      possible before ③ and irrevocable after ③), directory not re-pointed;
//   6. Migration-ID idempotence: replaying the same (player, request_id)
//      returns the cached success receipt without re-running orchestration
//      (target anchor / persisted profile / directory epoch all untouched);
//   7. Duplicate takeover rejection: target authoritative epoch high-water
//      mark — a 937 direct dial to the target with new_epoch <= the epoch
//      already taken over is rejected (duplicate takeover; no snapshot landed,
//      no adopt);
//   8. Late input rejection (frozen source read-only): after 933, session
//      rebind denied, DB save wire denied, anchor progress writes silently
//      rejected (anti-dirt), settlement charges held with AvatarUnavailable
//      instead of applied (late settlement must not double-post — duplicate
//      settlement rejection relies on both SettlementLedger idempotence and
//      freeze denial).

#include "apollo/net/discovery/udp_transport.hpp"
#include "apollo/protocol/messages.hpp"
#include "login/login_server.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/database_service.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store/store_dial.hpp"
#include "squad_instance/settlement_ledger.hpp"
#include "player_store/player_store.hpp"
#include "store_host.hpp"

#include <chrono>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace disco = apollo::net::discovery;
namespace session = apollo::game::session;
namespace base = apollo::game::base;
namespace migration = player_store::migration;
namespace protocol = apollo::protocol;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

// Polling predicate (10 ms tick; reports/intake/migration are all async)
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

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-migration-chain-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Migration command (942 → 943): in and out through the real dispatchRequest intake face
migration::MigrateReply migrate(online_directory::OnlineDirectory& directory,
                                std::uint64_t player_id, std::uint16_t source_port,
                                std::uint16_t target_port, std::uint32_t target_zone) {
    migration::MigrateRequest req;
    req.request_id = 1;
    req.player_id = player_id;
    req.source_host = "127.0.0.1";
    req.source_port = source_port;
    req.target_host = "127.0.0.1";
    req.target_port = target_port;
    req.target_zone_id = target_zone;
    const auto reply = directory.dispatchRequest(migration::encodeFrame(req));
    migration::MigrateReply out;
    protocol::SessionID sid = 0;
    require(migration::decodeFrame(reply, out, sid), "migrate reply undecodable");
    return out;
}

base::SessionBinding binding_of(std::uint64_t session_id, std::uint32_t gateway_id) {
    base::SessionBinding binding;
    binding.session_id = session_id;
    binding.gateway_id = gateway_id;
    return binding;
}

void migration_chain() {
    TemporaryDirectory files;

    // ---- Mirror consumer (observation face for ④ immediate push + SessionMoved deltas) ----
    disco::UdpFeed mirror_feed;
    require(mirror_feed.open(0, "127.0.0.1"), "mirror feed did not bind");
    session::DirectoryMirror mirror;
    auto pump_mirror = [&] {
        std::uint8_t buf[disco::kMaxDatagramSize];
        std::size_t len = 0;
        while (mirror_feed.try_receive(buf, sizeof(buf), len)) {
            mirror.on_datagram(buf, len);
        }
    };

    // ---- Directory owner: Login (recovery intake for two reporting parties + mirror face; death face off) ----
    login::LoginConfig login_config;
    login_config.host = "127.0.0.1";
    login_config.directoryEnabled = true;
    login_config.directoryPort = 0;  // kernel-assigned (start() uses listenPort to detect assembly)
    login_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    login_config.directoryEpochPath = (files.path / "epoch/online.epoch").string();
    login_config.mirrorHost = "127.0.0.1";
    login_config.mirrorPort = mirror_feed.port();
    login_config.mirrorSnapshotMs = 30000;  // periodic face stays out of the drill window — mirror only takes ④ immediate push / deltas
    login_config.recoveryPort = 45913;      // enabling the face needs an explicit port
    login_config.recoveryExpected = 2;      // two World reporting parties
    login_config.recoveryTimeoutMs = 15000;

    login::LoginServer login(login_config);
    login.start();
    require(login.recoveryListenPort() == 45913, "recovery intake did not listen");

    // ---- Source Base host (zone 2): seeded profile 42 (source of truth for pre/post-migration profile consistency) ----
    player_store::PlayerStoreConfig old_store;
    old_store.host = "127.0.0.1";
    old_store.m1Enabled = true;
    old_store.m1Port = 46131;
    old_store.m1SelfName = "base";
    old_store.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    old_store.dataDir = (files.path / "old/players").string();
    old_store.journalPath = (files.path / "old/journal/persist.log").string();

    player_store::PlayerData seeded{};
    seeded.playerId = 42;
    seeded.username = "mig";
    seeded.level = 7;
    seeded.exp = 1234;
    seeded.hp = 66;
    {
        player_store::DatabaseService database(old_store);
        require(database.initialize(), "profile database initialization failed");
        require(database.createPlayer(seeded), "profile creation failed");
        database.shutdown();
    }

    // ---- Target Base host (zone 5, takes over empty) ----
    player_store::PlayerStoreConfig new_store = old_store;
    new_store.m1Port = 46141;
    new_store.dataDir = (files.path / "new/players").string();
    new_store.journalPath = (files.path / "new/journal/persist.log").string();

    // Target starts first (construction order decides the arrival order of the
    // two reporting parties within the same intake drain batch — target reports
    // first = source reports last, so it has the final word; if the frozen
    // source anchor were still reporting, the directory would stably sit on the
    // source zone 2 across drains and sampling would always see it — without a
    // filter this test fails deterministically, not by phase luck)
    StoreHost world_new(new_store, login.recoveryListenPort(), 22, 5, 400);
    StoreHost world_old(old_store, login.recoveryListenPort(), 21, 2, 400);
    require(world_old.store->m1_listen_port() == 46131 &&
                world_new.store->m1_listen_port() == 46141,
            "player store M1 faces did not listen");

    // Recovery convergence (both reporting parties reported) → gate opens. The
    // StoreHost report pump matches production base semantics (a full re-report
    // every interval) — keep pumping during the wait window so reports never
    // dry up
    pump_until([&] {
        world_old.pump();
        world_new.pump();
        return login.onlineDirectory()->bindSession(42, binding_of(4242, 7));
    }, 15000, "recovery convergence");

    // ---- Session registration + source anchor (real adoption path) ----
    require(login.onlineDirectory()->bindSession(43, binding_of(4343, 8)),
            "player 43 bind refused");
    require(login.onlineDirectory()->bindSession(44, binding_of(4444, 9)),
            "player 44 bind refused");
    require(world_old.store->adoptPlayer(42, seeded.toJson(), 4242, 7, 2),
            "player 42 adopt failed");
    require(world_old.store->adoptPlayer(44, "", 4444, 9, 2),
            "player 44 adopt failed");

    // Post-adopt report refresh → intake lands in the directory: the registered
    // row carries hosting zone 2 (the baseline for the later re-point / no
    // re-point assertions — the old WorldApp host pumped itself every tick in
    // its gameLoop, so the stand-in explicitly waits for reports here)
    pump_until([&] {
        world_old.pump();
        world_new.pump();
        const auto* e42 = login.onlineDirectory()->directory().find(42);
        const auto* e44 = login.onlineDirectory()->directory().find(44);
        return e42 != nullptr && e42->zone_id == 2 && e44 != nullptr &&
               e44->zone_id == 2;
    }, 10000, "post-adopt report intake");
    const auto epoch_before =
        login.onlineDirectory()->directory().find(42)->anchor_epoch;

    // ---- Failure recovery A: unreachable source = clean rejection (directory untouched — entry field-for-field identical to pre-migration) ----
    {
        const auto* before = login.onlineDirectory()->directory().find(43);
        require(before != nullptr, "player 43 entry missing before failed migrate");
        const session::PlayerDirectory::Entry snapshot = *before;
        const auto reply =
            migrate(*login.onlineDirectory(), 43, 46000, 46141, 5);
        require(!reply.ok, "migrate to unreachable source unexpectedly succeeded");
        const auto* entry = login.onlineDirectory()->directory().find(43);
        require(entry != nullptr, "player 43 entry missing after failed migrate");
        require(entry->zone_id == snapshot.zone_id &&
                    entry->state == snapshot.state &&
                    entry->anchor_epoch == snapshot.anchor_epoch &&
                    entry->binding.session_id == snapshot.binding.session_id,
                "failed migrate disturbed directory entry");
    }

    // ---- Failure recovery B: unreachable target (freeze already in effect) = honest failure + old side stays put ----
    {
        const auto reply =
            migrate(*login.onlineDirectory(), 44, 46131, 46000, 5);
        require(!reply.ok, "migrate to unreachable target unexpectedly succeeded");
        const auto avatar = world_old.store->findAvatar(44);
        require(avatar != nullptr &&
                    avatar->state() == base::AvatarState::Transferring,
                "frozen source avatar not in Transferring after failed handoff");
        const auto* entry = login.onlineDirectory()->directory().find(44);
        require(entry && entry->zone_id == 2,
                "failed handoff must not re-point directory");
    }

    // ---- Mainline migration: ① freeze → ② snapshot pull → ③ handover → ④ re-point ----
    const auto reply =
        migrate(*login.onlineDirectory(), 42, 46131, 46141, 5);
    require(reply.ok, "player 42 migration failed");
    require(reply.new_epoch == epoch_before + 1, "epoch did not advance by one");

    // 1. Source-side freeze form (⑤ old side stays put — honest boundary: writes caught by the backstop)
    {
        const auto avatar = world_old.store->findAvatar(42);
        require(avatar != nullptr &&
                    avatar->state() == base::AvatarState::Transferring,
                "source avatar not frozen after migration");
    }
    // 2. Target confirmation: anchor activated + original home zone retained + session/gateway dual anchors
    {
        const auto avatar = world_new.store->findAvatar(42);
        require(avatar != nullptr, "target avatar missing after migration");
        require(avatar->state() == base::AvatarState::Online,
                "target avatar not Online");
        require(avatar->home_zone_id() == 2,
                "target avatar lost home zone (原区服)");
        require(avatar->session_binding().session_id == 4242 &&
                    avatar->session_binding().gateway_id == 7,
                "target avatar session/gateway binding not restored");
    }
    // 2b. Export consistency: target persisted profile fields == source seeded profile
    {
        std::ifstream in(new_store.dataDir + "/player_42.json",
                         std::ios::binary);
        require(in.good(), "target profile file missing");
        std::string json((std::istreambuf_iterator<char>(in)),
                         std::istreambuf_iterator<char>());
        const auto landed = player_store::PlayerData::fromJson(json);
        require(landed.playerId == 42 && landed.level == 7 && landed.exp == 1234 &&
                    landed.hp == 66 && landed.username == "mig",
                "target profile does not match source snapshot");
    }
    // 3. Route switch: directory re-pointed (zone 5 + epoch) + ④ immediate push reaching the mirror
    {
        const auto* entry = login.onlineDirectory()->directory().find(42);
        require(entry && entry->zone_id == 5, "directory zone not re-pointed");
        require(entry->anchor_epoch == reply.new_epoch,
                "directory epoch not advanced");
        pump_until([&] {
            pump_mirror();
            const auto* mirrored = mirror.find(42);
            return mirrored != nullptr && mirrored->zone_id == 5 &&
                   mirrored->anchor_epoch == reply.new_epoch;
        }, 8000, "immediate snapshot to mirror");
    }
    // 4. Report refresh must not roll back the re-point (multi-period sampling:
    //    the frozen source anchor is out of the registered set — only the target
    //    zone reports 42; any sampled tick with zone != 5 means the source
    //    Transferring anchor is still reporting back and rolling it over)
    for (int i = 0; i < 12; ++i) {
        std::this_thread::sleep_for(150ms);
        world_old.pump();
        world_new.pump();
        pump_mirror();
        const auto* entry = login.onlineDirectory()->directory().find(42);
        require(entry && entry->zone_id == 5,
                "periodic full report regressed re-pointed zone");
        const auto* mirrored = mirror.find(42);
        require(mirrored && mirrored->zone_id == 5,
                "mirror zone regressed after periodic reports");
    }

    // 6. Migration-ID idempotence: replaying the same (player, request_id) =
    //    cached success receipt, no re-run (target anchor / persisted profile /
    //    directory epoch all untouched — duplicate orchestration must not take
    //    over twice)
    {
        std::string landed_json;
        {
            std::ifstream in(new_store.dataDir + "/player_42.json",
                             std::ios::binary);
            landed_json.assign((std::istreambuf_iterator<char>(in)),
                               std::istreambuf_iterator<char>());
        }
        const auto replay =
            migrate(*login.onlineDirectory(), 42, 46131, 46141, 5);
        require(replay.ok, "replayed migrate must return cached success");
        require(replay.new_epoch == reply.new_epoch,
                "replayed migrate must not advance epoch");
        const auto* entry = login.onlineDirectory()->directory().find(42);
        require(entry && entry->anchor_epoch == reply.new_epoch,
                "directory epoch advanced by replayed migrate");
        const auto avatar = world_new.store->findAvatar(42);
        require(avatar != nullptr &&
                    avatar->state() == base::AvatarState::Online &&
                    avatar->session_binding().session_id == 4242,
                "replayed migrate disturbed target avatar");
        {
            std::ifstream in(new_store.dataDir + "/player_42.json",
                             std::ios::binary);
            std::string json((std::istreambuf_iterator<char>(in)),
                             std::istreambuf_iterator<char>());
            require(json == landed_json,
                    "replayed migrate rewrote target profile");
        }
    }
    // 7. Duplicate takeover rejection: target authoritative epoch high-water mark (new_epoch <= already-taken-over epoch = reject)
    {
        migration::HandoffRequest stale;
        stale.player_id = 42;
        stale.request_id = 2;
        stale.new_epoch = 1;  // high-water mark already 2 (mainline migration took over) — stale epoch replay
        stale.session_id = 4242;
        stale.gateway_id = 7;
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", 46141);
        require(dial.ready() && dial.waitUp(), "target store dial failed");
        const auto raw = dial.call(migration::encodeFrame(stale));
        require(raw.has_value(), "stale handoff reply missing");
        migration::HandoffReply hr;
        protocol::SessionID sid = 0;
        require(migration::decodeFrame(*raw, hr, sid) && !hr.accepted,
                "stale handoff not rejected");
        require(hr.error_message.find("duplicate takeover") != std::string::npos,
                "stale handoff rejection must name duplicate takeover");
        dial.shutdown();
        const auto avatar = world_new.store->findAvatar(42);
        require(avatar != nullptr && avatar->state() == base::AvatarState::Online,
                "rejected takeover disturbed target avatar");
    }
    // 8. Late input rejection (frozen source read-only — Transferring accepts no write faces)
    {
        // 8a. Session rebind denied (binding columns unchanged)
        require(!world_old.store->bindSession(42, binding_of(9999, 9)),
                "late session bind on frozen avatar accepted");
        const auto avatar = world_old.store->findAvatar(42);
        require(avatar != nullptr &&
                    avatar->state() == base::AvatarState::Transferring &&
                    avatar->session_binding().session_id == 4242,
                "late bind disturbed frozen avatar");
        // 8b. DB save wire denied (a late client save must not restore write state)
        protocol::DbSaveRequest save;
        save.playerId = 42;
        save.jsonData = seeded.toJson();
        player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "login", "world",
                                     "127.0.0.1", 46131);
        require(dial.ready() && dial.waitUp(), "source store dial failed");
        const auto raw = dial.call(protocol::MessageCodec::encode(save, 0));
        require(raw.has_value(), "late db save reply missing");
        const auto hdr = protocol::MessageCodec::parseHeader(*raw);
        require(static_cast<protocol::MessageType>(hdr.type) ==
                    protocol::MessageType::DB_SAVE_RESPONSE,
                "late db save reply type wrong");
        const auto body = std::vector<std::uint8_t>(
            raw->begin() + sizeof(protocol::MessageHeader), raw->end());
        const auto resp =
            protocol::MessageCodec::decodeBody<protocol::DbSaveResponse>(body);
        require(!resp.success, "late db save on frozen avatar accepted");
        const auto after = world_old.store->findAvatar(42);
        require(after != nullptr &&
                    after->state() == base::AvatarState::Transferring,
                "late db save broke frozen read-only state");
        dial.shutdown();
        // 8c. Anchor progress writes silently rejected (late business writes do
        // not enter the in-memory ledger — anti-dirt + no double settlement;
        // anchor exp = the profile's startup-seeded value — no late-write stacking)
        after->add_progress("exp", 100);
        require(after->progress("exp") == seeded.exp && !after->needs_save(),
                "frozen avatar accepted progress write");
        // 8d. Settlement charge face: the frozen anchor means the old Base
        // business intake refuses it (958 does not accept Transferring) → the
        // ledger holds the charge instead of applying it (late settlement must
        // not stack onto already-frozen data; the double-post risk is settled
        // by the Base-side refusal — the ledger does not resolve local anchors,
        // todo L84 cross-boundary discipline)
        squad_instance::SettlementLedger ledger;
        ledger.begin({42});
        std::uint64_t credit_seq = 1;
        ledger.set_business_sink([&world_old, &credit_seq](std::uint64_t pid,
                                                           std::int64_t score,
                                                           std::uint64_t settlement_id) {
            player_store::business::ScoreCreditRequest req;
            req.request_id = ++credit_seq;
            req.player_id = pid;
            req.score = score;
            req.settlement_id = settlement_id;
            const auto reply =
                world_old.store->dispatchRequest(player_store::business::encodeFrame(req));
            player_store::business::ScoreCreditReply rep;
            apollo::protocol::SessionID sid = 0;
            if (reply.empty() ||
                !player_store::business::decodeFrame(reply, rep, sid)) {
                return squad_instance::SettlementLedger::ApplyError::AvatarUnavailable;
            }
            return rep.accepted
                       ? squad_instance::SettlementLedger::ApplyError::Ok
                       : squad_instance::SettlementLedger::ApplyError::AvatarUnavailable;
        });
        require(ledger.apply(42, 50) ==
                    squad_instance::SettlementLedger::ApplyError::AvatarUnavailable,
                "late settlement on frozen avatar not held");
        require(ledger.snapshot().pending == 1 && ledger.snapshot().applied == 0,
                "held settlement disturbed ledger state");
    }

    login.stop();
    // Host close out: StoreHost self-stops on destruction (report face first,
    // then store, as scope exits).
}

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: migration chain requires POSIX UDP/TCP\n";
    return 0;
#else
    try {
        migration_chain();
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "Migration chain passed\n";
    return 0;
#endif
}
