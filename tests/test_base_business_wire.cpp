// Base business admission face (958/959) real-process chain acceptance (P1 core business and settlement migration):
// standalone PlayerStore host (M1 admission face; StoreHost in the pure store slot -- no report face) +
// StoreDial genuine dialing (same underlay as the migration family; the handshake only verifies route_version):
//   1. Normal ledger entry: adoptPlayer creates the anchor -> 958 -> accepted=1, and the score accumulates into the anchor's exp
//      (asserted via the progress reading, not logs -- aligned with AvatarRewardSink semantics);
//   2. Player without an anchor -> accepted=0 (deferred semantics, no throw and no crash);
//   3. After a freeze (933 genuine dial -> Transferring), 958 -> accepted=0 (late settlement
//      rejected -- cross-domain double-credit defense);
//   4. SettlementLedger wired to the business admission face: sink = 958/959 wire -> apply Ok +
//      double-apply AlreadyApplied (idempotence lives in the caller's ledger; the second attempt never reaches the wire);
//   5. Admission face down -> AvatarUnavailable deferral (unreachable transport follows the same deferral semantics).

#include "apollo/game/social/party.hpp"
#include "apollo/game/world/world.hpp"
#include "online_directory/online_directory.hpp"
#include "player_store/business_wire.hpp"
#include "player_store/migration_wire.hpp"
#include "player_store/player_store.hpp"
#include "player_store/settlement_base_router.hpp"
#include "player_store/store_dial.hpp"
#include "squad_instance/settlement_id.hpp"
#include "squad_instance/settlement_ledger.hpp"
#include "squad_instance/settlement_record_store.hpp"
#include "squad_instance/squad_instance.hpp"
#include "store_host.hpp"

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <stdexcept>
#include <thread>
#include <vector>

namespace {
namespace business = player_store::business;
namespace migration = player_store::migration;
namespace session = apollo::game::session;
using squad_instance::SettlementLedger;

void require(bool value, const char* message) {
    if (!value) throw std::runtime_error(message);
}

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-base-business-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

business::ScoreCreditReply fire_credit(player_store::StoreDial& dial,
                                        std::uint64_t request_id,
                                        std::uint64_t player_id,
                                        std::int64_t score,
                                        std::uint32_t zone,
                                        std::uint64_t settlement_id = 0) {
    business::ScoreCreditRequest req;
    req.request_id = request_id;
    req.player_id = player_id;
    req.score = score;
    req.source_zone_id = zone;
    req.settlement_id = settlement_id;
    auto reply = dial.call(business::encodeFrame(req));
    require(reply.has_value(), "score credit wire: no reply (store face down)");
    business::ScoreCreditReply rep;
    apollo::protocol::SessionID sid = 0;
    require(business::decodeFrame(*reply, rep, sid),
            "score credit wire: undecodable reply");
    require(rep.player_id == player_id && rep.request_id == request_id,
            "score credit reply correlation broken");
    return rep;
}

// Ledger business admission sink: same wiring as the WorldApp assembly (958/959 full frames in and out; unreachable face /
// malformed reply / admission rejection all defer -- fire_credit's strong assertions are only for the online step).
SettlementLedger::ApplyError wire_sink(player_store::StoreDial& dial,
                                       std::uint64_t& seq,
                                       std::uint64_t player_id,
                                       std::int64_t score,
                                       std::uint64_t settlement_id = 0) {
    business::ScoreCreditRequest req;
    req.request_id = ++seq;
    req.player_id = player_id;
    req.score = score;
    req.source_zone_id = 2;
    req.settlement_id = settlement_id;
    const auto reply = dial.call(business::encodeFrame(req));
    business::ScoreCreditReply rep;
    apollo::protocol::SessionID sid = 0;
    if (!reply || !business::decodeFrame(*reply, rep, sid)) {
        return SettlementLedger::ApplyError::AvatarUnavailable;  // transport unreachable
    }
    return rep.accepted ? SettlementLedger::ApplyError::Ok
                        : SettlementLedger::ApplyError::AvatarUnavailable;
}

void base_business_wire() {
    TemporaryDirectory files;

    player_store::PlayerStoreConfig store_config;
    store_config.host = "127.0.0.1";
    store_config.m1Enabled = true;
    store_config.m1Port = 0;  // kernel-assigned (read back by the dialing face)
    store_config.m1SelfName = "base";
    store_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_config.dataDir = (files.path / "players").string();
    store_config.journalPath = (files.path / "journal/persist.log").string();

    StoreHost base(store_config, 0, 0, 0, 0);  // pure store slot (no report face)
    require(base.store->m1_listen_port() != 0, "base store did not listen");

    player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "world", "base",
                                 "127.0.0.1", base.store->m1_listen_port());
    require(dial.ready(), "store dial did not assemble");
    require(dial.waitUp(), "store dial did not reach base face");

    // ---- 1. Normal ledger entry (score accumulates into the anchor's exp) ----
    require(base.store->adoptPlayer(7, "", 7001, 5, 2), "player 7 adopt failed");
    {
        const auto rep = fire_credit(dial, 1, 7, 120, 2);
        require(rep.accepted, "score credit on live avatar not accepted");
        const auto avatar = base.store->findAvatar(7);
        require(avatar != nullptr, "player 7 avatar missing after credit");
        require(avatar->progress("exp") == 120,
                "credited score did not land on avatar exp");
    }

    // ---- 2. Player without an anchor -> accepted=0 ----
    {
        const auto rep = fire_credit(dial, 2, 999, 50, 2);
        require(!rep.accepted, "score credit on unknown player accepted");
        require(!rep.error_message.empty(),
                "unaccepted credit reply missing reason");
    }

    // ---- 3. Freeze (933) -> late settlement rejected (nothing lands while Transferring -- cross-domain double-credit defense) ----
    require(base.store->adoptPlayer(8, "", 7002, 6, 2), "player 8 adopt failed");
    {
        migration::FreezeRequest freeze;
        freeze.player_id = 8;
        freeze.request_id = 10;
        auto reply = dial.call(migration::encodeFrame(freeze));
        require(reply.has_value(), "freeze wire: no reply");
        migration::FreezeReply fr;
        apollo::protocol::SessionID sid = 0;
        require(migration::decodeFrame(*reply, fr, sid) && fr.accepted,
                "freeze on player 8 not accepted");
    }
    {
        const auto rep = fire_credit(dial, 3, 8, 60, 2);
        require(!rep.accepted, "score credit on transferring avatar accepted");
    }

    // ---- 4. SettlementLedger wired to business admission: settlement_id passes through + idempotence ----
    // (L132: the stable gameplay/settlement ID is fixed at begin -- unchanged by retries or lost-reply replays)
    require(base.store->adoptPlayer(9, "", 7003, 7, 2), "player 9 adopt failed");
    {
        SettlementLedger ledger;
        ledger.begin({9}, 9001);  // the ledger does not resolve anchors (data ownership is in Base; the only ledger-entry path = a business request)
        std::uint64_t seq = 100;
        ledger.set_business_sink([&](std::uint64_t player_id, std::int64_t score,
                                     std::uint64_t settlement_id) {
            return wire_sink(dial, seq, player_id, score, settlement_id);
        });
        require(ledger.apply(9, 80) == SettlementLedger::ApplyError::Ok,
                "ledger business apply not Ok");
        require(ledger.apply(9, 80) == SettlementLedger::ApplyError::AlreadyApplied,
                "ledger double apply not idempotent");
        const auto avatar = base.store->findAvatar(9);
        require(avatar != nullptr && avatar->progress("exp") == 80,
                "ledger business credit did not land exactly once");
        const auto snap = ledger.snapshot();
        require(snap.applied == 1 && snap.pending == 0 && snap.complete,
                "ledger snapshot wrong after business apply");
        // Lost-reply replay (same settlement ID, new request_id): Base is idempotent -- acceptance does not double-credit
        const auto dup = fire_credit(dial, 101, 9, 80, 2, 9001);
        require(dup.accepted && dup.duplicate && dup.settlement_id == 9001,
                "replayed settlement id not flagged duplicate");
        require(avatar->progress("exp") == 80,
                "replayed settlement id double credited exp");
    }

    // ---- 5. D12 "database already wrote, reply lost -> retrying the same settlement ID does not double-credit" persistent closed loop ----
    // (the core of L132 settlement idempotence: the ring persists with the archive = one persistence unit with exp, so a replay hit does not double-credit)
    require(base.store->adoptPlayer(11, "", 7004, 8, 2), "player 11 adopt failed");
    {
        const auto first = fire_credit(dial, 300, 11, 100, 2, 4242);
        require(first.accepted && !first.duplicate && first.settlement_id == 4242,
                "first settlement credit not accepted");
        const auto avatar = base.store->findAvatar(11);
        require(avatar != nullptr && avatar->progress("exp") == 100,
                "first settlement did not land exp");
        base.store->flushDirtyAvatars("test_d12");  // the ring persists with the archive (same persistence unit)
        // Lost-reply replay (new request_id, same settlement ID) -> duplicate, and exp is not double-credited
        const auto replay = fire_credit(dial, 301, 11, 100, 2, 4242);
        require(replay.accepted && replay.duplicate && replay.settlement_id == 4242,
                "lost-reply replay not flagged duplicate");
        require(avatar->progress("exp") == 100,
                "lost-reply replay double credited exp");
        // Persistence assertion: the archive JSON carries the ring (after a Base restart, replaying the same settlement ID still does not double-credit)
        std::ifstream in((files.path / "players" / "player_11.json").string());
        const std::string profile((std::istreambuf_iterator<char>(in)),
                                  std::istreambuf_iterator<char>());
        require(profile.find("4242") != std::string::npos,
                "settled ring not persisted to profile json");
        // Migration takeover (same terms as the 937 adopt): archive JSON -> the new-zone anchor seeds the ring -> replay does not double-credit
        require(base.store->adoptPlayer(11, profile, 8001, 8, 2),
                "player 11 re-adopt failed");
        const auto replay2 = fire_credit(dial, 302, 11, 100, 2, 4242);
        require(replay2.accepted && replay2.duplicate,
                "re-adopted avatar re-credited lost-reply replay");
        require(avatar->progress("exp") == 100,
                "re-adopted avatar double credited exp");
    }

    // ---- 6. Admission face down -> AvatarUnavailable deferral (the score is retained, nothing is lost) ----
    {
        SettlementLedger ledger;
        ledger.begin({10});
        std::uint64_t seq = 200;
        ledger.set_business_sink([&](std::uint64_t player_id, std::int64_t score,
                                     std::uint64_t settlement_id) {
            return wire_sink(dial, seq, player_id, score, settlement_id);
        });
        base.store->stop();  // the Base admission face goes away (real death topology: face closed)
        require(ledger.apply(10, 90) ==
                    SettlementLedger::ApplyError::AvatarUnavailable,
                "ledger apply on down base face not deferred");
        require(ledger.snapshot().pending == 1 && ledger.snapshot().applied == 0,
                "deferred settlement disturbed ledger state");
    }

    dial.shutdown();
}

// D19 real old/new business decode compatibility (958/959 field-evolution sample: request+reply gain
// settlement_id, reply gains duplicate; the legacy shape = 4 fields) -- dialing a real Base admission face:
//   1. Legacy writes, new reads: a legacy-shaped request frame is accepted by the new decoder (settlement_id=0 falls into the
//      "legacy terms record no replay" ring semantics); a legacy-shaped reply frame is accepted by the new decoder (duplicate=false);
//   2. New writes, legacy reads: a new-shaped frame is rejected whole-frame by the legacy implementation snapshot
//      (decodeFrameLegacyStrict: common prefix + done()) -- no silent truncation, no mistaken acceptance;
//   3. Non-upgraded client (legacy-shaped request -> new Base): the reply echoes the legacy shape back, matching the request frame's shape (the legacy side's
//      strict whole-frame decode passes); exp still lands; repeated legacy-shaped requests are not misjudged as duplicates (0 = legacy terms
//      record no replay, each entry lands as-is); the frozen (Transferring) and no-anchor state transitions
//      return the legacy shape accepted=0 (deferral semantics unchanged);
//   4. Frame discipline: unknown trailing bytes after a legacy-shaped body (a future shape) are rejected whole-frame by the new side, not swallowed by default.
void base_business_wire_d19_compat() {
    TemporaryDirectory files;

    player_store::PlayerStoreConfig store_config;
    store_config.host = "127.0.0.1";
    store_config.m1Enabled = true;
    store_config.m1Port = 0;
    store_config.m1SelfName = "base";
    store_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_config.dataDir = (files.path / "players").string();
    store_config.journalPath = (files.path / "journal/persist.log").string();

    StoreHost base(store_config, 0, 0, 0, 0);
    require(base.store->m1_listen_port() != 0, "d19 base store did not listen");

    player_store::StoreDial dial(APOLLO_TEST_ROUTE_JSON, "world", "base",
                                 "127.0.0.1", base.store->m1_listen_port());
    require(dial.ready(), "d19 store dial did not assemble");
    require(dial.waitUp(), "d19 store dial did not reach base face");

    require(base.store->adoptPlayer(21, "", 7101, 9, 2), "player 21 adopt failed");
    require(base.store->adoptPlayer(22, "", 7102, 10, 2), "player 22 adopt failed");

    // ---- 1. Legacy writes, new reads (frame level: legacy-shaped bytes -> new decoder) ----
    {
        business::ScoreCreditRequest legacy_req;
        legacy_req.request_id = 1;
        legacy_req.player_id = 21;
        legacy_req.score = 40;
        legacy_req.source_zone_id = 2;
        legacy_req.settlement_id = 999;  // dropped by the encoder (the legacy shape has no such field)
        const auto legacy_frame = business::encodeFrameLegacy(legacy_req);
        business::ScoreCreditRequest parsed;
        apollo::protocol::SessionID sid = 0;
        require(business::decodeFrame(legacy_frame, parsed, sid),
                "legacy request frame rejected by new decoder");
        require(parsed.request_id == 1 && parsed.player_id == 21 &&
                    parsed.score == 40 && parsed.source_zone_id == 2 &&
                    parsed.settlement_id == 0,
                "legacy request decoded fields wrong (settlement_id must default 0)");
        // The legacy snapshot still accepts legacy-shaped frames (the baseline for interop between both sides)
        business::ScoreCreditRequest legacy_parsed;
        require(business::decodeFrameLegacyStrict(legacy_frame, legacy_parsed, sid),
                "legacy request frame rejected by legacy snapshot decoder");
    }
    {
        business::ScoreCreditReply legacy_rep;
        legacy_rep.request_id = 1;
        legacy_rep.player_id = 21;
        legacy_rep.accepted = true;
        legacy_rep.settlement_id = 777;  // dropped by the encoder
        legacy_rep.duplicate = true;     // dropped by the encoder
        const auto legacy_frame = business::encodeFrameLegacy(legacy_rep);
        business::ScoreCreditReply parsed;
        apollo::protocol::SessionID sid = 0;
        require(business::decodeFrame(legacy_frame, parsed, sid),
                "legacy reply frame rejected by new decoder");
        require(parsed.accepted && parsed.settlement_id == 0 && !parsed.duplicate,
                "legacy reply decoded fields wrong (defaults must be 0/false)");
    }

    // ---- 2. New writes, legacy reads (frame level: new-shaped bytes -> whole-frame rejection by the legacy snapshot) ----
    {
        business::ScoreCreditRequest req;
        req.request_id = 2;
        req.player_id = 21;
        req.score = 10;
        req.source_zone_id = 2;
        req.settlement_id = 777;
        const auto frame = business::encodeFrame(req);
        business::ScoreCreditRequest parsed;
        apollo::protocol::SessionID sid = 0;
        require(!business::decodeFrameLegacyStrict(frame, parsed, sid),
                "new request frame must be rejected by legacy snapshot decoder");

        business::ScoreCreditReply rep;
        rep.request_id = 2;
        rep.player_id = 21;
        rep.accepted = true;
        rep.settlement_id = 777;
        business::ScoreCreditReply rep_parsed;
        require(!business::decodeFrameLegacyStrict(business::encodeFrame(rep),
                                                   rep_parsed, sid),
                "new reply frame must be rejected by legacy snapshot decoder");
    }

    // ---- 3. Non-upgraded client x new Base (genuine dial: legacy-shaped request -> legacy-shaped reply echoed back) ----
    {
        business::ScoreCreditRequest legacy_req;
        legacy_req.request_id = 3;
        legacy_req.player_id = 21;
        legacy_req.score = 40;
        legacy_req.source_zone_id = 2;
        const auto reply = dial.call(business::encodeFrameLegacy(legacy_req));
        require(reply.has_value(), "d19 legacy credit wire: no reply");
        // The reply is legacy-shaped: both the new decoder and the legacy snapshot decode the whole frame
        business::ScoreCreditReply rep;
        apollo::protocol::SessionID sid = 0;
        require(business::decodeFrame(*reply, rep, sid),
                "legacy-echoed reply rejected by new decoder");
        business::ScoreCreditReply legacy_rep;
        apollo::protocol::SessionID legacy_sid = 0;
        require(business::decodeFrameLegacyStrict(*reply, legacy_rep, legacy_sid),
                "legacy-echoed reply rejected by legacy snapshot decoder");
        require(legacy_sid == sid, "legacy-echoed reply session lost");
        require(rep.accepted && !rep.duplicate && rep.settlement_id == 0,
                "legacy credit reply fields wrong");
        require(rep.request_id == 3 && rep.player_id == 21,
                "legacy credit reply correlation broken");
        const auto avatar = base.store->findAvatar(21);
        require(avatar != nullptr && avatar->progress("exp") == 40,
                "legacy credit did not land exp");
        // Legacy terms have no stable settlement ID: repeated legacy-shaped requests each land as-is (0 = no replay-recording ring)
        legacy_req.request_id = 4;
        legacy_req.score = 5;
        const auto reply2 = dial.call(business::encodeFrameLegacy(legacy_req));
        require(reply2.has_value(), "d19 legacy repeat wire: no reply");
        business::ScoreCreditReply rep2;
        require(business::decodeFrame(*reply2, rep2, sid),
                "legacy repeat reply undecodable");
        require(rep2.accepted && !rep2.duplicate,
                "legacy repeat wrongly flagged duplicate");
        require(avatar->progress("exp") == 45,
                "legacy repeat did not accumulate (old-style must not dedupe)");
        // A new-shaped request still gets a full-field reply (echo is decided by frame shape, not value -- even a new-shaped request
        // with settlement_id=0 gets a full-field reply)
        business::ScoreCreditRequest new_req;
        new_req.request_id = 5;
        new_req.player_id = 21;
        new_req.score = 1;
        new_req.source_zone_id = 2;  // settlement_id = 0 (explicit legacy value in a new-shaped frame)
        const auto reply3 = dial.call(business::encodeFrame(new_req));
        require(reply3.has_value(), "d19 zero-id new-shape wire: no reply");
        business::ScoreCreditReply rep3;
        require(business::decodeFrame(*reply3, rep3, sid) && rep3.settlement_id == 0,
                "zero-id new-shape reply undecodable or fields wrong");
        require(!business::decodeFrameLegacyStrict(*reply3, rep3, sid),
                "zero-id new-shape reply must carry full fields (frame-shape echo)");
    }

    // ---- 3b. State-transition compatibility: frozen (Transferring) and no-anchor -> legacy-shaped accepted=0 ----
    {
        migration::FreezeRequest freeze;
        freeze.player_id = 22;
        freeze.request_id = 11;
        auto fr_reply = dial.call(migration::encodeFrame(freeze));
        require(fr_reply.has_value(), "d19 freeze wire: no reply");
        migration::FreezeReply fr;
        apollo::protocol::SessionID sid = 0;
        require(migration::decodeFrame(*fr_reply, fr, sid) && fr.accepted,
                "d19 freeze on player 22 not accepted");

        business::ScoreCreditRequest legacy_req;
        legacy_req.request_id = 6;
        legacy_req.player_id = 22;
        legacy_req.score = 30;
        legacy_req.source_zone_id = 2;
        auto reply = dial.call(business::encodeFrameLegacy(legacy_req));
        require(reply.has_value(), "d19 frozen legacy wire: no reply");
        business::ScoreCreditReply rep;
        require(business::decodeFrame(*reply, rep, sid) && !rep.accepted &&
                    !rep.error_message.empty(),
                "frozen avatar legacy credit must defer (accepted=0 with reason)");
        require(business::decodeFrameLegacyStrict(*reply, rep, sid),
                "frozen legacy reply must stay legacy-shaped");

        legacy_req.request_id = 7;
        legacy_req.player_id = 31337;  // no anchor
        reply = dial.call(business::encodeFrameLegacy(legacy_req));
        require(reply.has_value(), "d19 unknown legacy wire: no reply");
        require(business::decodeFrame(*reply, rep, sid) && !rep.accepted,
                "unknown player legacy credit must defer");
    }

    // ---- 3c. New World x new Base: full-field replies + settlement_id idempotence as before ----
    {
        business::ScoreCreditRequest req;
        req.request_id = 8;
        req.player_id = 21;
        req.score = 20;
        req.source_zone_id = 2;
        req.settlement_id = 777;
        auto reply = dial.call(business::encodeFrame(req));
        require(reply.has_value(), "d19 new-shape wire: no reply");
        business::ScoreCreditReply rep;
        apollo::protocol::SessionID sid = 0;
        require(business::decodeFrame(*reply, rep, sid) && rep.accepted &&
                    !rep.duplicate && rep.settlement_id == 777,
                "new-shape credit reply fields wrong");
        business::ScoreCreditReply legacy_rep;
        require(!business::decodeFrameLegacyStrict(*reply, legacy_rep, sid),
                "new-shape reply must be rejected by legacy snapshot decoder");
        const auto avatar = base.store->findAvatar(21);
        require(avatar != nullptr && avatar->progress("exp") == 66,
                "new-shape credit did not land exp");
        // Replay of the same settlement ID -> duplicate with no double-credit (no regression of the existing L132 semantics)
        req.request_id = 9;
        reply = dial.call(business::encodeFrame(req));
        require(reply.has_value() && business::decodeFrame(*reply, rep, sid) &&
                    rep.accepted && rep.duplicate,
                "settlement replay not flagged duplicate");
        require(avatar->progress("exp") == 66, "settlement replay double credited");
    }

    // ---- 4. Frame discipline: unknown trailing bytes after a legacy-shaped body (a future shape) are rejected whole-frame ----
    {
        business::ScoreCreditRequest legacy_req;
        legacy_req.request_id = 10;
        legacy_req.player_id = 21;
        legacy_req.score = 1;
        legacy_req.source_zone_id = 2;
        auto body = business::encodeBodyLegacy(legacy_req);
        body.push_back(0xAB);
        body.push_back(0xCD);  // remnants of an unknown future field (counted in header.length)
        const auto frame =
            business::encodeLegacyFrame(std::move(body), business::ScoreCreditRequest::TYPE, 0);
        business::ScoreCreditRequest parsed;
        apollo::protocol::SessionID sid = 0;
        require(!business::decodeFrame(frame, parsed, sid),
                "unknown trailing bytes must be rejected (no silent truncation)");
    }

    dial.shutdown();
}

// D12 per-Base settlement routing (partial-success slice with multiple Bases in one zone) real chain: a real OnlineDirectory
// M1 control face (917/918 dispatch passthrough) x two independent StoreHosts at distinct endpoints (A/B) --
//   1. The routing row carries the owning Base endpoint (a real assignWorld verdict): registered players are resolved via 917/918
//      and then dialed per player over 958 -- A-owned players land on A, B-owned players land on B, with exp booked to each its own ledger;
//   2. A repeated send for the same player hits the endpoint cache (no re-resolution); players not registered in the directory fall back to a single Base;
//   3. Endpoint-migration catch-up: the owning Base's face goes down -> the first dial fails (deferral semantics); after the directory is repointed, a
//      redial to the new endpoint lands the entry (the failure cleared the cache -- re-resolution takes effect); replaying the same settlement_id is Base-idempotent with no double-credit;
//   4. Zero regression of legacy terms: directory face unconfigured (port 0) = always use the single-Base backstop, and a misdirected anchor at the wrong endpoint
//      is rejected by the Base anchor check (cross-Base double-credit defense -- no phantom value and no ledger entry).
void settlement_base_router_multi_base() {
    TemporaryDirectory files;
    player_store::PlayerStoreConfig store_a;
    store_a.host = "127.0.0.1";
    store_a.m1Enabled = true;
    store_a.m1Port = 0;
    store_a.m1SelfName = "base";
    store_a.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_a.dataDir = (files.path / "a/players").string();
    store_a.journalPath = (files.path / "a/journal/persist.log").string();
    StoreHost base_a(store_a, 0, 0, 0, 0);
    require(base_a.store->m1_listen_port() != 0, "router base A did not listen");

    player_store::PlayerStoreConfig store_b;
    store_b.host = "127.0.0.1";
    store_b.m1Enabled = true;
    store_b.m1Port = 0;
    store_b.m1SelfName = "base";
    store_b.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_b.dataDir = (files.path / "b/players").string();
    store_b.journalPath = (files.path / "b/journal/persist.log").string();
    StoreHost base_b(store_b, 0, 0, 0, 0);
    require(base_b.store->m1_listen_port() != 0, "router base B did not listen");

    // Real OnlineDirectory + M1 control face (ephemeral; drain not set -- assign is admitted).
    online_directory::OnlineDirectory directory(0);
    directory.set_m1_face(0, APOLLO_TEST_ROUTE_JSON);
    directory.start();
    require(directory.listenPort() != 0, "router directory face did not listen");

    // Anchors distributed across two Bases (101/103 on A; 104/102 on B -- 102 joined B as migration evolved).
    require(base_a.store->adoptPlayer(101, "", 7101, 5, 2), "adopt 101 failed");
    require(base_a.store->adoptPlayer(103, "", 7103, 5, 2), "adopt 103 failed");
    require(base_b.store->adoptPlayer(104, "", 7104, 5, 2), "adopt 104 failed");
    require(base_b.store->adoptPlayer(102, "", 7102, 5, 2), "adopt 102 failed");

    // Directory roster: bind + assign (the resolve threshold = both binding and assignment present --
    // the login's real dial to the owning Base endpoint becomes a row along with the routing verdict; 101/103 -> A, 104/102 -> B).
    const auto seed_assignment = [&directory](std::uint64_t player_id,
                                              const std::string& host,
                                              std::uint16_t port) {
        apollo::game::base::SessionBinding binding;
        binding.session_id = player_id;
        binding.gateway_id = 1;
        binding.gateway_addr = "tcp://127.0.0.1:9002";
        binding.session_version = 1;
        require(directory.bindSession(player_id, binding), "router bind failed");
        apollo::game::base::WorldAssignment assignment;
        assignment.world_id = 2;
        assignment.space_id = 1;
        assignment.route_version = 1;
        assignment.base_host = host;
        assignment.base_port = port;
        require(directory.assignWorld(player_id, assignment), "router assign failed");
    };
    seed_assignment(101, "127.0.0.1", base_a.store->m1_listen_port());
    seed_assignment(103, "127.0.0.1", base_a.store->m1_listen_port());
    seed_assignment(104, "127.0.0.1", base_b.store->m1_listen_port());
    seed_assignment(102, "127.0.0.1", base_b.store->m1_listen_port());

    player_store::SettlementBaseRouter::Config config;
    config.route_json = APOLLO_TEST_ROUTE_JSON;
    config.self_name = "world";
    config.default_host = "127.0.0.1";
    config.default_port = base_a.store->m1_listen_port();  // single-Base backstop = A
    config.directory_host = "127.0.0.1";
    config.directory_port = directory.listenPort();
    player_store::SettlementBaseRouter router(std::move(config));

    std::uint64_t seq = 500;
    const auto make_req = [&seq](std::uint64_t player_id, std::int64_t score,
                                 std::uint64_t settlement_id) {
        business::ScoreCreditRequest req;
        req.request_id = ++seq;
        req.player_id = player_id;
        req.score = score;
        req.source_zone_id = 2;
        req.settlement_id = settlement_id;
        return req;
    };

    // ---- 1. Per-player routing: A-owned lands on A, B-owned lands on B (no cross-booking) ----
    require(router.send(101, make_req(101, 120, 9001)),
            "router per-player credit to A not accepted");
    require(router.send(104, make_req(104, 90, 9002)),
            "router per-player credit to B not accepted");
    {
        const auto avatar_a = base_a.store->findAvatar(101);
        require(avatar_a != nullptr && avatar_a->progress("exp") == 120,
                "player 101 exp did not land on base A");
        require(base_a.store->findAvatar(104) == nullptr,
                "player 104 anchor leaked onto base A");
        const auto avatar_b = base_b.store->findAvatar(104);
        require(avatar_b != nullptr && avatar_b->progress("exp") == 90,
                "player 104 exp did not land on base B");
        require(base_b.store->findAvatar(101) == nullptr,
                "player 101 anchor leaked onto base B");
    }
    require(router.resolve_count() == 2, "first sends did not resolve via 917/918");

    // ---- 2. Endpoint cache hit without re-resolution; directory-unregistered players use the single-Base backstop ----
    require(router.send(101, make_req(101, 30, 9003)),
            "router cached credit to A not accepted");
    require(router.resolve_count() == 2 && router.cache_hit_count() == 1,
            "known player re-resolved directory instead of cache hit");
    // 103 not registered: resolution miss (counter rises) falls back to A -- not cached (directory absence is not ownership)
    require(router.send(103, make_req(103, 40, 9004)),
            "router unassigned player fallback not accepted");
    {
        const auto avatar_a = base_a.store->findAvatar(101);
        require(avatar_a != nullptr && avatar_a->progress("exp") == 150,
                "player 101 exp accumulation broken");
        const auto avatar_103 = base_a.store->findAvatar(103);
        require(avatar_103 != nullptr && avatar_103->progress("exp") == 40,
                "fallback credit did not land on default base A");
    }

    // ---- 3. Endpoint-migration catch-up: B's face goes down -> the first dial defers; after the directory is repointed to A, a redial lands;
    //         replaying the same settlement_id is Base-idempotent with no double-credit ----
    base_b.store->stop();  // B's owning endpoint goes away (real death topology: face closed)
    require(!router.send(102, make_req(102, 60, 9005)),
            "credit on down base endpoint reported accepted");
    // Directory repointed (endpoint migration complete: ownership B -> A)
    {
        apollo::game::base::WorldAssignment moved;
        moved.world_id = 2;
        moved.space_id = 1;
        moved.route_version = 2;
        moved.base_host = "127.0.0.1";
        moved.base_port = base_a.store->m1_listen_port();
        require(directory.assignWorld(102, moved), "router re-assign failed");
        require(base_a.store->adoptPlayer(102, "", 7102, 5, 2),
                "re-adopt 102 on A failed");
    }
    require(router.send(102, make_req(102, 60, 9005)),
            "router moved player credit not accepted after re-assign");
    require(router.send(102, make_req(102, 60, 9005)),
            "router moved player replay not accepted");
    {
        const auto avatar = base_a.store->findAvatar(102);
        require(avatar != nullptr && avatar->progress("exp") == 60,
                "moved player 102 exp wrong on A (missing or double credited)");
        const auto avatar_b = base_b.store->findAvatar(102);
        require(avatar_b == nullptr || avatar_b->progress("exp") == 0,
                "player 102 credited on the dead/old base B");
    }

    // ---- 4. Zero regression of legacy terms: directory face unconfigured = always the single-Base backstop; a misdirected anchor at the wrong endpoint is
    //         rejected by the Base anchor check (cross-Base double-credit defense) ----
    player_store::SettlementBaseRouter::Config single;
    single.route_json = APOLLO_TEST_ROUTE_JSON;
    single.self_name = "world";
    single.default_host = "127.0.0.1";
    single.default_port = base_a.store->m1_listen_port();
    player_store::SettlementBaseRouter single_router(std::move(single));
    require(single_router.send(103, make_req(103, 20, 9006)),
            "single-base fallback credit not accepted");
    require(single_router.resolve_count() == 1,
            "single-base fallback attempted directory resolution");
    // 104 is owned by B (anchor not on A): the fallback endpoint A rejects (accepted=0) -- no phantom value and no ledger entry
    require(!single_router.send(104, make_req(104, 20, 9007)),
            "misrouted credit on A accepted despite anchor on B");
    {
        const auto avatar = base_a.store->findAvatar(103);
        require(avatar != nullptr && avatar->progress("exp") == 60,
                "single-base fallback accumulation broken");
        require(base_a.store->findAvatar(104) == nullptr,
                "misrouted credit created phantom anchor on A");
    }

    directory.stop();
}

// D12 #2 service-level multi-Base partial success on a real chain (L133 orchestration slice): SquadInstanceService
// assembles a real SettlementBaseRouter business seam (same as the production CellApp -- 958 carries a stable settlement ID
// and is dialed per player to the owning Base over 917/918) x two independent StoreHosts x a real OnlineDirectory x
// a recovery record face (D13):
//   1. Confirmation split across Bases: the B-owned member lands on B first via per-player routing, and the recovery record notes per-member
//      intent+confirm -- each Base closes out its own book and neither waits for the other;
//   2. Partial success: B's face goes down -> A-owned members still land on A and confirm independently (a B failure does not drag A),
//      while B-owned members defer (AvatarUnavailable) -- the intent is recorded before the business face, so a deferral
//      does not lose the score due to be sent;
//   3. Ledger catch-up discipline: retry only re-submits deferred members -- confirmed members send no further business request
//      (the seam call counter does not advance);
//   4. Recovery catch-up: after endpoint migration (directory repointed + re-anchor), the periodic redrive (the record-face path,
//      with cross-restart semantics) catches up deferred members -- the record is deleted once all confirmations are done; the ledger path later
//      re-submits the same settlement ID, and the Base dedup ring closes it out without double-credit.
void squad_settlement_multi_base_partial_success() {
    TemporaryDirectory files;

    player_store::PlayerStoreConfig store_a;
    store_a.host = "127.0.0.1";
    store_a.m1Enabled = true;
    store_a.m1Port = 0;
    store_a.m1SelfName = "base";
    store_a.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_a.dataDir = (files.path / "a/players").string();
    store_a.journalPath = (files.path / "a/journal/persist.log").string();
    StoreHost base_a(store_a, 0, 0, 0, 0);
    require(base_a.store->m1_listen_port() != 0, "settlement base A did not listen");

    player_store::PlayerStoreConfig store_b;
    store_b.host = "127.0.0.1";
    store_b.m1Enabled = true;
    store_b.m1Port = 0;
    store_b.m1SelfName = "base";
    store_b.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    store_b.dataDir = (files.path / "b/players").string();
    store_b.journalPath = (files.path / "b/journal/persist.log").string();
    StoreHost base_b(store_b, 0, 0, 0, 0);
    require(base_b.store->m1_listen_port() != 0, "settlement base B did not listen");

    online_directory::OnlineDirectory directory(0);
    directory.set_m1_face(0, APOLLO_TEST_ROUTE_JSON);
    directory.start();
    require(directory.listenPort() != 0, "settlement directory face did not listen");

    constexpr std::uint64_t kLeader = 100;   // owned by A
    constexpr std::uint64_t kMemberB = 101;  // owned by B
    constexpr std::uint64_t kMemberC = 102;  // owned by B

    require(base_a.store->adoptPlayer(kLeader, "", 7100, 5, 2),
            "settlement adopt leader failed");
    require(base_b.store->adoptPlayer(kMemberB, "", 7101, 5, 2),
            "settlement adopt member B failed");
    require(base_b.store->adoptPlayer(kMemberC, "", 7102, 5, 2),
            "settlement adopt member C failed");

    const auto seed_assignment = [&directory](std::uint64_t player_id,
                                              const std::string& host,
                                              std::uint16_t port) {
        apollo::game::base::SessionBinding binding;
        binding.session_id = player_id;
        binding.gateway_id = 1;
        binding.gateway_addr = "tcp://127.0.0.1:9002";
        binding.session_version = 1;
        require(directory.bindSession(player_id, binding), "settlement bind failed");
        apollo::game::base::WorldAssignment assignment;
        assignment.world_id = 2;
        assignment.space_id = 1;
        assignment.route_version = 1;
        assignment.base_host = host;
        assignment.base_port = port;
        require(directory.assignWorld(player_id, assignment),
                "settlement assign failed");
    };
    seed_assignment(kLeader, "127.0.0.1", base_a.store->m1_listen_port());
    seed_assignment(kMemberB, "127.0.0.1", base_b.store->m1_listen_port());
    seed_assignment(kMemberC, "127.0.0.1", base_b.store->m1_listen_port());

    player_store::SettlementBaseRouter::Config config;
    config.route_json = APOLLO_TEST_ROUTE_JSON;
    config.self_name = "world";
    config.default_host = "127.0.0.1";
    config.default_port = base_a.store->m1_listen_port();  // single-Base backstop = A
    config.directory_host = "127.0.0.1";
    config.directory_port = directory.listenPort();
    player_store::SettlementBaseRouter router(std::move(config));

    // Service assembly (completed before the first admission opens the ledger): stable settlement ID salt + recovery record face + a real routing
    // business seam (same as the production CellApp: 958 carries the settlement ID, router false = defer).
    apollo::game::social::PartyManager parties;
    apollo::game::world::World world;
    auto* party = parties.create(1, kLeader);
    party->add_member(kMemberB);
    party->add_member(kMemberC);
    squad_instance::SquadInstanceService service(parties, &world, 1);
    service.register_world(1, 4);
    service.set_settlement_id_salt(9);
    service.set_settlement_record_dir((files.path / "records").string());

    std::uint64_t seq = 800;
    std::map<std::uint64_t, std::uint64_t> sink_calls;
    service.set_business_sink(
        [&](std::uint64_t player_id, std::int64_t score,
            std::uint64_t settlement_id) {
            ++sink_calls[player_id];
            business::ScoreCreditRequest req;
            req.request_id = ++seq;
            req.player_id = player_id;
            req.score = score;
            req.source_zone_id = 2;
            req.settlement_id = settlement_id;
            return router.send(player_id, req)
                       ? SettlementLedger::ApplyError::Ok
                       : SettlementLedger::ApplyError::AvatarUnavailable;
        });

    squad_instance::SettlementRecordStore records((files.path / "records").string());

    squad_instance::LaunchRequest request;
    request.party_id = 1;
    request.requester_id = kLeader;
    request.map_id = 42;
    request.map_name = "settlement-map";
    const auto launch = service.launch(request);
    require(launch.error == squad_instance::LaunchError::Ok,
            "settlement service launch refused");
    const auto sid = squad_instance::compose_settlement_id(9, launch.instance_id);
    require(sid != 0, "settlement id composed to zero");

    // ---- 1. Confirmation split across Bases: the B-owned member lands on B (per-player routing), and the record notes
    //         intent+confirm -- zero anchors and zero score on the A side ----
    require(service.credit_settlement(1, kMemberB, 30) ==
                SettlementLedger::ApplyError::Ok,
            "member B credit via router not accepted");
    {
        const auto avatar = base_b.store->findAvatar(kMemberB);
        require(avatar != nullptr && avatar->progress("exp") == 30,
                "member B exp did not land on base B");
        require(base_a.store->findAvatar(kMemberB) == nullptr,
                "member B anchor leaked onto base A");
        const auto snap = service.settlement(1);
        require(snap.has_value() && snap->applied == 1 && !snap->complete,
                "settlement ledger did not open with roster");
        const auto loaded = records.load_all();
        require(loaded.size() == 1 &&
                    loaded[0].lifecycle == squad_instance::SettlementLifecycle::Pending &&
                    loaded[0].intent.at(kMemberB) == 30 &&
                    loaded[0].confirmed.count(kMemberB) == 1,
                "record did not capture member B intent+confirm");
    }

    // ---- 2. Partial success: B's face goes down -- A members confirm independently without being dragged; B members defer without losing
    //         their intent (the intent is recorded before the business face) ----
    base_b.store->stop();
    require(service.credit_settlement(1, kLeader, 50) ==
                SettlementLedger::ApplyError::Ok,
            "leader credit dragged by down base B");
    require(service.credit_settlement(1, kMemberC, 20) ==
                SettlementLedger::ApplyError::AvatarUnavailable,
            "member C credit on down base reported accepted");
    {
        const auto avatar = base_a.store->findAvatar(kLeader);
        require(avatar != nullptr && avatar->progress("exp") == 50,
                "leader exp did not land on base A");
        require(base_b.store->findAvatar(kLeader) == nullptr,
                "leader anchor leaked onto base B");
        require(base_a.store->findAvatar(kMemberC) == nullptr,
                "pending member C credited on base A early");
        const auto snap = service.settlement(1);
        require(snap.has_value() && snap->applied == 2 && snap->pending == 1 &&
                    !snap->complete,
                "partial settlement ledger state wrong");
        const auto loaded = records.load_all();
        require(loaded.size() == 1 && loaded[0].intent.size() == 3 &&
                    loaded[0].intent.at(kMemberC) == 20 &&
                    loaded[0].confirmed.count(kMemberC) == 0,
                "pending member intent not preserved while base down");
    }

    // ---- 3. Ledger catch-up discipline: retry only re-submits deferred members -- confirmed members' seam call count
    //         does not advance (no business request re-sent) ----
    require(service.retry_settlement(1) == 0,
            "retry against down base reported progress");
    require(sink_calls.at(kLeader) == 1 && sink_calls.at(kMemberB) == 1 &&
                sink_calls.at(kMemberC) == 2,
            "retry re-sent confirmed members instead of pending only");

    // ---- 4. Recovery catch-up: endpoint migration (directory repointed + re-anchor) -> the periodic redrive catches up without
    //         double-credit -> the record is deleted as done; the ledger path's re-submission hits the Base dedup ring ----
    {
        apollo::game::base::WorldAssignment moved;
        moved.world_id = 2;
        moved.space_id = 1;
        moved.route_version = 2;
        moved.base_host = "127.0.0.1";
        moved.base_port = base_a.store->m1_listen_port();
        require(directory.assignWorld(kMemberC, moved),
                "settlement re-assign failed");
        require(base_a.store->adoptPlayer(kMemberC, "", 7102, 5, 2),
                "re-adopt member C on A failed");
    }
    const auto redriven = service.maybe_redrive_pending(
        std::chrono::milliseconds{1000}, std::chrono::steady_clock::now(),
        /*link_ready=*/true);
    require(redriven == 1, "cadence redrive did not pick up the pending record");
    require(sink_calls.at(kMemberC) == 3,
            "redrive sent member C more than once");
    require(service.settlement_record_state(sid) == std::nullopt,
            "fully confirmed record not deleted");
    require(base_a.store->findAvatar(kMemberC) != nullptr &&
                base_a.store->findAvatar(kMemberC)->progress("exp") == 20,
            "member C exp wrong on A after redrive (missing or double credit)");
    require(base_b.store->findAvatar(kMemberB)->progress("exp") == 30,
            "member B exp changed after unrelated redrive");
    // The record-face path does not touch the ledger: ledger-deferred members are closed out by the catch-up path -- re-submitting the
    // same settlement ID hits the Base dedup ring (a duplicate reply still counts as accepted), and the score is not double-credited.
    require(service.retry_settlement(1) == 1,
            "ledger retry did not close the outstanding member");
    require(base_a.store->findAvatar(kMemberC)->progress("exp") == 20 &&
                base_a.store->findAvatar(kLeader)->progress("exp") == 50,
            "duplicate settlement replay double credited on base A");
    require(service.settlement(1)->complete, "settlement not complete");
    require(service.retry_settlement(1) == 0,
            "completed settlement re-credited");
    require(service.maybe_redrive_pending(
                std::chrono::milliseconds{1000},
                std::chrono::steady_clock::now() + std::chrono::seconds{2},
                /*link_ready=*/true) == 0,
            "deleted record redriven after completion");

    directory.stop();
}

} // namespace

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: base business wire requires POSIX TCP\n";
    return 0;
#else
    try {
        base_business_wire();
        base_business_wire_d19_compat();
        settlement_base_router_multi_base();
        squad_settlement_multi_base_partial_success();
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "Base business wire passed\n";
    return 0;
#endif
}
