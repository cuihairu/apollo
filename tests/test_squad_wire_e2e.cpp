// Squad instance real-path end to end (P2 real uplink/downlink):
//   client frame (native protocol) -> real gateway M1Egress (contract translation + 932 envelope)
//   -> real WorldApp M1 receiver (gameLoop intent consumption) -> SquadInstanceService
//   execution side -> result/state frames (native protocol) -> contract 939 client_deliver
//   -> gateway client_deliver outlet -> client session.
//
// Assertion contract: downlink completion evidence = the protocol frame content
// received at the egress client delivery outlet (broadcastToViewers logs do not
// count); uplink completion evidence = the result frame returned for a
// service-accepted request. All TCP: WorldApp's own gameLoop pump link; the
// test thread only pumps egress and polls.

#include "world_app/world_app.hpp"
#include "cell_host.hpp"
#include "gateway/m1_egress.hpp"
#include "player_store/player_store.hpp"
#include "squad_instance/settlement_credential_store.hpp"
#include "store_host.hpp"
#include "apollo/protocol/codec.hpp"
#include "apollo/game/base/avatar_reward_sink.hpp"
#include "base/player_store_eligibility_view.hpp"
#include "base/squad_validation_service.hpp"
#include "base/world_squad_client.hpp"

#include <chrono>
#include <filesystem>
#include <iostream>
#include <set>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace std::chrono_literals;
namespace protocol = apollo::protocol;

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
        ("apollo-squad-e2e-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Received client frame (session id + protocol type + raw body); the ground
// truth source for downlink assertions.
struct DeliveredFrame {
    std::uint64_t session_id;
    std::uint16_t type;
    std::vector<std::uint8_t> body;
};

class ClientFace {
public:
    void accept(std::uint64_t session_id, const std::vector<std::uint8_t>& payload) {
        const auto header = protocol::MessageCodec::parseHeader(payload);
        frames_.push_back({session_id, header.type,
                           std::vector<std::uint8_t>(payload.begin() +
                                                         sizeof(protocol::MessageHeader),
                                                     payload.end())});
    }

    std::vector<DeliveredFrame> take(std::uint16_t type) {
        std::vector<DeliveredFrame> out;
        for (auto& frame : frames_) {
            if (frame.type == type) out.push_back(frame);
        }
        return out;
    }

    std::size_t total() const { return frames_.size(); }

private:
    std::vector<DeliveredFrame> frames_;
};

// pump_until: pump egress one tick + poll the predicate (uplink acceptance and
// downlink return frames are all asynchronous).
template <typename Pred>
void pump_until(gateway::M1Egress& egress, Pred&& done, int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error("pump_until deadline exceeded");
        }
        egress.pump(now_ms());
        std::this_thread::sleep_for(10ms);
    }
    egress.pump(now_ms());
}

protocol::CellCreateEntity make_player_spawn(std::uint64_t player_id) {
    protocol::CellCreateEntity msg;
    msg.entityId = player_id;  // P0-2: player identity = create-request entity id (contract defect window)
    msg.entityType = protocol::EntityType::PLAYER;
    msg.spaceId = 0;  // default scene
    return msg;
}

void squad_wire_e2e() {
    TemporaryDirectory files;

    // Base host (L19 profile ownership switch): profile anchor on base;
    // settlement accounting is dialed by the World business-acceptance side
    // (958/959 return business requests - P1 basic business and settlement
    // migration).
    player_store::PlayerStoreConfig base_config;
    base_config.host = "127.0.0.1";
    base_config.m1Enabled = true;
    base_config.m1Port = 0;  // kernel-assigned: test reads back via m1_listen_port()
    base_config.m1SelfName = "base";
    base_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    base_config.dataDir = (files.path / "base/players").string();
    base_config.journalPath = (files.path / "base/journal/persist.log").string();
    StoreHost base(base_config, 0, 0, 0, 0);  // store-only seat (no reporting side)
    require(base.store->m1_listen_port() != 0, "base store did not listen");

    world_app::WorldAppConfig world_config;
    world_config.worldId = 44;
    world_config.host = "127.0.0.1";
    world_config.m1Port = 0;  // kernel-assigned: test reads back via listenPort()
    world_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    // Settlement accounting business-acceptance side dials base (0 = degraded
    // pending-accounting state; fully wired in this e2e).
    world_config.baseBusinessPort = base.store->m1_listen_port();

    // Settlement credential directory (L67 dedup-credential production wiring)
    // + preseeded credential for party 2's leader (party id allocation is
    // deterministic, nextPartyId_ starts at 1): after startup load/backfill,
    // party 2's launch-consumption marker lets battle settlement idempotently
    // reject leader 100's score against the already-persisted credential.
    world_config.settlementCredentialDir = (files.path / "world/settlements").string();
    {
        squad_instance::SettlementCredentialStore seeded(
            world_config.settlementCredentialDir);
        require(seeded.record_applied(2, 100, 33), "credential seed write failed");
    }

    world_app::WorldApp world(world_config);
    world.start();
    require(world.m1Link().listenPort() != 0, "World M1 link did not listen");
    cell_test::CellHost cell;
    cell.config = world_config;
    cell.config.cellId = 21;
    require(cell.start(world.m1Link().listenPort(), 21, 0, &world.m1Link()), "cell host started");
    cell.set_world_link(&world.m1Link());
    cell.pump_until_registered();
    require(cell.registered(), "cell registered with world");
    auto* squads = cell.squads();
    require(squads != nullptr, "Squad service not hosted");

    gateway::M1EgressConfig egress_config;
    egress_config.host = "127.0.0.1";
    egress_config.port = world.m1Link().listenPort();
    egress_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto egress = gateway::makeM1Egress(std::move(egress_config));
    require(egress->start(), "Gateway M1 egress did not start");

    ClientFace clients;
    egress->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t /*gateway_id*/,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });

    // Sessions enter the scene (real uplink: CELL_CREATE_ENTITY -> WorldApp
    // session binding side). Sessions 9001/9002/9003 <-> players 100/101/102.
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> roster{
        {9001, 100}, {9002, 101}, {9003, 102}};
    // Roster member profile adoption (Base host real adoption path:
    // session/gateway dual anchor + carrying domain 44)
    for (const auto [session_id, player_id] : roster) {
        require(base.store->adoptPlayer(player_id, "", session_id, 12, 44),
                "base adopt failed");
    }
    for (const auto [session_id, player_id] : roster) {
        const auto frame = protocol::MessageCodec::encode(make_player_spawn(player_id),
                                                          session_id);
        require(egress->forwardIntent(session_id, frame), "spawn intent refused");
    }

    // ---- Create party (session 9001 / player 100 is leader) ----
    pump_until(*egress, [&] { return egress->worldConnected(); }, 5000);
    require(egress->forwardIntent(
                9001, protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9001)),
            "party create refused");
    protocol::PartyResult created{};
    pump_until(*egress,
               [&] {
                   for (const auto& frame : clients.take(
                            static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT))) {
                       if (frame.session_id != 9001) continue;
                       created = protocol::MessageCodec::decodeBody<protocol::PartyResult>(
                           frame.body);
                   }
                   return created.op ==
                              static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                          created.code == 0;
               },
               5000)
        ;
    const auto party_id = created.partyId;
    require(party_id > 0, "server did not allocate party id");

    // ---- Two members join the party ----
    for (const auto [session_id, player_id] :
         {std::pair{9002u, 101u}, std::pair{9003u, 102u}}) {
        (void)player_id;
        protocol::PartyJoinRequest join;
        join.partyId = party_id;
        require(egress->forwardIntent(session_id, protocol::MessageCodec::encode(join, session_id)),
                "party join refused");
    }
    pump_until(*egress,
               [&] {
                   return clients.take(static_cast<std::uint16_t>(
                                              protocol::MessageType::PARTY_RESULT))
                              .size() >= 3;
               },
               5000);

    // ---- Launch instance (leader only) ----
    protocol::SquadLaunch launch;
    launch.partyId = party_id;
    launch.mapId = 0;  // server default
    require(egress->forwardIntent(
                9001, protocol::MessageCodec::encode(launch, 9001)),
            "squad launch refused");
    protocol::SquadResult launch_result{};
    pump_until(*egress,
               [&] {
                   for (const auto& frame : clients.take(
                            static_cast<std::uint16_t>(protocol::MessageType::SQUAD_RESULT))) {
                       if (frame.session_id != 9001) continue;
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
                       if (decoded.op == static_cast<std::int32_t>(protocol::SquadOp::SQUAD_LAUNCH))
                           launch_result = decoded;
                   }
                   return launch_result.code != 0 ||
                          (launch_result.partyId == party_id &&
                           launch_result.instanceId != 0 && launch_result.worldId == 44 &&
                           launch_result.sceneId != 0);
               },
               5000);
    require(launch_result.code == 0, "squad launch rejected");

    // ---- All members enter ----
    for (const auto session_id : {9001u, 9002u, 9003u}) {
        protocol::SquadEnter enter;
        enter.partyId = party_id;
        require(egress->forwardIntent(session_id, protocol::MessageCodec::encode(enter, session_id)),
                "squad enter refused");
    }
    pump_until(*egress,
               [&] {
                   std::size_t ok = 0;
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_RESULT))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
                       if (decoded.op == static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER) &&
                           decoded.code == 0)
                           ++ok;
                   }
                   return ok >= 3;
               },
               5000);

    // ---- Leader starts gameplay: host sets the goal + spawns monsters
    // (skeleton gameplay content) ----
    protocol::SquadStart start;
    start.partyId = party_id;
    require(egress->forwardIntent(9001, protocol::MessageCodec::encode(start, 9001)),
            "squad start refused");
    std::vector<DeliveredFrame> running_states;
    pump_until(*egress,
               [&] {
                   running_states.clear();
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(frame.body);
                       if (decoded.partyId == party_id && decoded.phase == 3 &&  // Running
                           !decoded.monsters.empty())
                           running_states.push_back(frame);
                   }
                   return !running_states.empty();
               },
               5000);
    // State frame broadcast to every session (9001/9002/9003 should all
    // receive the Running state)
    {
        std::set<std::uint64_t> reached;
        for (const auto& frame : running_states) reached.insert(frame.session_id);
        require(reached.size() == 3, "Running state did not reach every roster session");
    }

    // ---- Kill reports (leader reports each monster the host spawned) ----
    const auto monsters = protocol::MessageCodec::decodeBody<protocol::SquadState>(
                              running_states.front().body)
                              .monsters;
    require(monsters.size() == 3, "host goal wave missing");
    for (const auto monster : monsters) {
        protocol::SquadKill kill;
        kill.partyId = party_id;
        kill.monsterEntityId = monster;
        require(egress->forwardIntent(9001, protocol::MessageCodec::encode(kill, 9001)),
                "squad kill refused");
        pump_until(*egress,
                   [&] {
                       for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                                protocol::MessageType::SQUAD_RESULT))) {
                           const auto decoded = protocol::MessageCodec::decodeBody<
                               protocol::SquadResult>(frame.body);
                           if (decoded.op ==
                                   static_cast<std::int32_t>(protocol::SquadOp::SQUAD_KILL) &&
                               decoded.code == 0 && decoded.partyId == party_id)
                               return true;
                       }
                       return false;
                   },
                   5000);
    }

    // ---- Settlement -> close out: terminal receipt (Destroyed) broadcast to
    // all + score anchored via battle ----
    std::set<std::uint64_t> destroyed_reached;
    pump_until(*egress,
               [&] {
                   destroyed_reached.clear();
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(frame.body);
                       if (decoded.partyId == party_id && decoded.phase == 7)  // Destroyed
                           destroyed_reached.insert(frame.session_id);
                   }
                   return destroyed_reached.size() == 3;
               },
               5000);
    require(destroyed_reached.size() == 3, "terminal state did not reach every roster session");
    // Settlement accounting (P1 basic business and settlement migration):
    // the return business request (958/959) really dials Base - the anchor exp
    // is read on the Base side (pending-accounting side is wired, score not
    // lost); close-out three-piece set (terminal reclamation + capacity return
    // + roster anchor Online on Base).
    require(squads->active_count() == 0, "instance binding not reclaimed");
    require(squads->used_capacity(44) == 0, "world capacity not returned");
    for (const auto [session_id, player_id] : roster) {
        const auto avatar = base.store->findAvatar(player_id);
        require(avatar != nullptr, "roster avatar missing on base after settlement");
        require(avatar->state() == apollo::game::base::AvatarState::Online,
                "roster avatar not Online after settlement");
    }
    {
        const auto avatar = base.store->findAvatar(100);
        require(avatar != nullptr && avatar->progress("exp") > 0,
                "killer settlement score did not reach base avatar");
    }

    // ---- Second round (party 2): end-to-end credential persistence
    // production wiring (L67) ----
    // Load/backfill in mesh: leader 100's second-round settlement score is
    // idempotently rejected against the persisted credential - Base exp stays
    // at the first-round value (without wiring/configuration the second
    // settlement would keep growing); after release erasure the credential
    // directory is empty (record -> launch consumption writeback -> release
    // erasure).
    const auto exp_after_first = base.store->findAvatar(100)->progress(
        apollo::game::base::AvatarRewardSink::kExpKey);
    require(exp_after_first > 0, "first run killer exp missing");

    require(egress->forwardIntent(
                9001, protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9001)),
            "party 2 create refused");
    std::uint64_t party2 = 0;
    pump_until(*egress,
               [&] {
                   std::size_t create_acks = 0;  // recomputed each tick (take replays all, guard against accumulation)
                   party2 = 0;
                   for (const auto& frame : clients.take(
                            static_cast<std::uint16_t>(protocol::MessageType::PARTY_RESULT))) {
                       if (frame.session_id != 9001) continue;
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                       if (decoded.op ==
                               static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                           decoded.code == 0) {
                           party2 = decoded.partyId;  // last write wins = newest create
                           ++create_acks;
                       }
                   }
                   return create_acks >= 2;  // first round + this round
               },
               5000);
    require(party2 == 2, "party id allocation not deterministic from 1");

    for (const auto session_id : {9002u, 9003u}) {
        protocol::PartyJoinRequest join;
        join.partyId = party2;
        require(egress->forwardIntent(
                    session_id, protocol::MessageCodec::encode(join, session_id)),
                "party 2 join refused");
    }
    pump_until(*egress,
               [&] {
                   return clients.take(static_cast<std::uint16_t>(
                                              protocol::MessageType::PARTY_RESULT))
                              .size() >= 6;  // first round 3 frames + this round 3 frames
               },
               5000);

    protocol::SquadLaunch launch2;
    launch2.partyId = party2;
    require(egress->forwardIntent(9001, protocol::MessageCodec::encode(launch2, 9001)),
            "squad 2 launch refused");
    protocol::SquadResult launch2_result{};
    pump_until(*egress,
               [&] {
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_RESULT))) {
                       if (frame.session_id != 9001) continue;
                       const auto decoded = protocol::MessageCodec::decodeBody<
                           protocol::SquadResult>(frame.body);
                       if (decoded.op ==
                               static_cast<std::int32_t>(protocol::SquadOp::SQUAD_LAUNCH) &&
                           decoded.partyId == party2)
                           launch2_result = decoded;
                   }
                   return launch2_result.code != 0 ||
                          (launch2_result.partyId == party2 &&
                           launch2_result.instanceId != 0 && launch2_result.worldId == 44);
               },
               5000);
    require(launch2_result.code == 0, "squad 2 launch rejected");

    const auto enter_acks = [&](std::uint64_t party) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::SQUAD_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
            if (decoded.op == static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER) &&
                decoded.code == 0 &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };
    for (const auto session_id : {9001u, 9002u, 9003u}) {
        protocol::SquadEnter enter;
        enter.partyId = party2;
        require(egress->forwardIntent(
                    session_id, protocol::MessageCodec::encode(enter, session_id)),
                "squad 2 enter refused");
    }
    pump_until(*egress, [&] { return enter_acks(party2) >= 3; }, 5000);

    protocol::SquadStart start2;
    start2.partyId = party2;
    require(egress->forwardIntent(9001, protocol::MessageCodec::encode(start2, 9001)),
            "squad 2 start refused");
    std::vector<DeliveredFrame> running2;
    pump_until(*egress,
               [&] {
                   running2.clear();
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(frame.body);
                       if (decoded.partyId == party2 && decoded.phase == 3 &&
                           !decoded.monsters.empty())
                           running2.push_back(frame);
                   }
                   return !running2.empty();
               },
               5000);
    const auto monsters2 = protocol::MessageCodec::decodeBody<protocol::SquadState>(
                               running2.front().body)
                               .monsters;
    require(monsters2.size() == 3, "squad 2 goal wave missing");

    const auto kill_acks = [&](std::uint64_t party) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::SQUAD_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
            if (decoded.op == static_cast<std::int32_t>(protocol::SquadOp::SQUAD_KILL) &&
                decoded.code == 0 &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };
    std::size_t killed2 = 0;
    for (const auto monster : monsters2) {
        protocol::SquadKill kill;
        kill.partyId = party2;
        kill.monsterEntityId = monster;
        require(egress->forwardIntent(9001, protocol::MessageCodec::encode(kill, 9001)),
                "squad 2 kill refused");
        ++killed2;
        const auto target = killed2;
        pump_until(*egress, [&] { return kill_acks(party2) >= target; }, 5000);
    }

    std::set<std::uint64_t> destroyed2;
    pump_until(*egress,
               [&] {
                   destroyed2.clear();
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(frame.body);
                       if (decoded.partyId == party2 && decoded.phase == 7)
                           destroyed2.insert(frame.session_id);
                   }
                   return destroyed2.size() == 3;
               },
               5000);
    require(destroyed2.size() == 3, "squad 2 terminal state incomplete");
    require(squads->active_count() == 0 && squads->used_capacity(44) == 0,
            "squad 2 binding not reclaimed");
    {
        const auto avatar = base.store->findAvatar(100);
        require(avatar != nullptr &&
                    avatar->progress(apollo::game::base::AvatarRewardSink::kExpKey) ==
                        exp_after_first,
                "restored credential did not dedup second settlement");
    }
    {
        squad_instance::SettlementCredentialStore after(
            world_config.settlementCredentialDir);
        require(after.load_all().empty(), "credentials not erased after release");
    }

    egress->stop();
    cell.stop();
    world.stop();
}

} // namespace

// Squad acceptance-reroute full-chain e2e (04 §4.3 acceptance-reroute batch,
// flag on): cell launch reroutes upstream under --squad-credentials-via-base —
// 972 (cell) → World relay → Base (real WorldSquadClient + eligibility stamp
// over the profile store) → 973 verdict + 974/975 capacity + 976 credential
// bundle → World relay route-back → cell intake → enter consumes the wire
// credential. Nothing is self-issued on the cell in this mode.
//
// Wire-negative coverage (the four drivable cases): 1119 missing (enter
// before the credential lands), 1122 reuse (double enter), 1123
// roster-changed (late party joiner grows the roster past the launch
// snapshot), 1120 expired (short grant window, scenario B). 1121 NotTarget
// is not wire-producible (needs a presented-credential fault injection) and
// stays at the face unit level. Leave-rearm rides the wire leave intent
// (contract 977): member B leaves over the wire and the re-enter succeeds
// (re-arm restores the single-consumption right) further down in stack B.
void squad_credential_via_base_e2e() {
    namespace protocol = apollo::protocol;
    using namespace std::chrono_literals;

    TemporaryDirectory files;

    // Base profile store (L19 anchor): eligibility source for all stacks
    // (exists + not-frozen stamps; the store is the same production host the
    // first-round e2e drives).
    player_store::PlayerStoreConfig base_config;
    base_config.host = "127.0.0.1";
    base_config.m1Enabled = true;
    base_config.m1Port = 0;
    base_config.m1SelfName = "base";
    base_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    base_config.dataDir = (files.path / "base/players").string();
    base_config.journalPath = (files.path / "base/journal/persist.log").string();
    StoreHost base(base_config, 0, 0, 0, 0);
    require(base.store->m1_listen_port() != 0, "base store did not listen");
    base::PlayerStoreEligibilityView squad_view{*base.store};

    // ---- Stack A: relay on, no Base dialed in — deterministic 1119 ----
    // The 972 relay-forward miss is a counted drop (dumb pipe, no retry), so
    // no credential can ever arrive: every enter reports CredentialMissing
    // (1119) without racing the issuance chain.
    world_app::WorldAppConfig world_a_config;
    world_a_config.worldId = 45;
    world_a_config.host = "127.0.0.1";
    world_a_config.m1Port = 0;
    world_a_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    world_a_config.squadValidationBasePeer = "base-squad-45";
    world_app::WorldApp world_a(world_a_config);
    world_a.start();
    require(world_a.m1Link().listenPort() != 0, "world A M1 link did not listen");

    cell_test::CellHost cell_a;
    cell_a.config = world_a_config;
    cell_a.config.cellId = 22;
    cell_a.config.squadCredentialsViaBase = true;
    require(cell_a.start(world_a.m1Link().listenPort(), 22, 0, &world_a.m1Link()),
            "cell A host started");
    cell_a.set_world_link(&world_a.m1Link());
    cell_a.pump_until_registered();
    auto* squads_a = cell_a.squads();
    require(squads_a != nullptr, "squad service not hosted on cell A");

    gateway::M1EgressConfig egress_a_config;
    egress_a_config.host = "127.0.0.1";
    egress_a_config.port = world_a.m1Link().listenPort();
    egress_a_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto egress_a = gateway::makeM1Egress(std::move(egress_a_config));
    require(egress_a->start(), "gateway M1 egress A did not start");
    ClientFace clients;
    egress_a->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t /*gateway_id*/,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });

    const auto pump_until_a = [&](auto&& done, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                throw std::runtime_error("stack A pump deadline exceeded");
            }
            egress_a->pump(now_ms());
            std::this_thread::sleep_for(10ms);
        }
        egress_a->pump(now_ms());
    };
    const auto squad_acks_a = [&](std::uint64_t party, std::int32_t op_want,
                                  std::int32_t want_code) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::SQUAD_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
            if (decoded.op == op_want && decoded.code == want_code &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };

    // Sessions 9101/9102/9103 <-> players 200/201/202, adopted through the
    // Base host's real adoption path.
    const std::vector<std::pair<std::uint64_t, std::uint64_t>> roster_a{
        {9101, 200}, {9102, 201}, {9103, 202}};
    for (const auto [session_id, player_id] : roster_a) {
        require(base.store->adoptPlayer(player_id, "", session_id, 12, 45),
                "base adopt failed");
        protocol::CellCreateEntity spawn;
        spawn.entityId = player_id;  // P0-2: player identity = create-request entity id
        spawn.entityType = protocol::EntityType::PLAYER;
        spawn.spaceId = 0;
        require(egress_a->forwardIntent(
                    session_id, protocol::MessageCodec::encode(spawn, session_id)),
                "spawn A intent refused");
    }
    pump_until_a([&] { return egress_a->worldConnected(); }, 5000);

    require(egress_a->forwardIntent(
                9101,
                protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9101)),
            "party A create refused");
    std::uint64_t party_a = 0;
    pump_until_a(
        [&] {
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id != 9101) continue;
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    decoded.code == 0)
                    party_a = decoded.partyId;
            }
            return party_a != 0;
        },
        5000);
    for (const auto session_id : {9102u, 9103u}) {
        protocol::PartyJoinRequest join;
        join.partyId = party_a;
        require(egress_a->forwardIntent(
                    session_id, protocol::MessageCodec::encode(join, session_id)),
                "party A join refused");
    }
    pump_until_a(
        [&] {
            std::size_t joins = 0;
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_JOIN) &&
                    decoded.code == 0)
                    ++joins;
            }
            return joins >= 2;
        },
        5000);

    std::cout << "  .. A: launch + 1119 x3" << std::endl;
    protocol::SquadLaunch launch_a;
    launch_a.partyId = party_a;
    require(egress_a->forwardIntent(
                9101, protocol::MessageCodec::encode(launch_a, 9101)),
            "squad A launch refused");
    pump_until_a([&] { return cell_a.cell->squad_validations_sent() >= 1; }, 5000);
    require(squads_a->admission_face()->size() == 0,
            "wire mode must not self-issue at acceptance");
    // The 972 forward miss is a counted drop (no Base peer online).
    pump_until_a([&] { return world_a.m1Link().squadRelayDrops() >= 1; }, 5000);
    for (const auto session_id : {9101u, 9102u, 9103u}) {
        protocol::SquadEnter enter;
        enter.partyId = party_a;
        require(egress_a->forwardIntent(
                    session_id, protocol::MessageCodec::encode(enter, session_id)),
                "squad A enter refused");
    }
    pump_until_a(
        [&] {
            return squad_acks_a(party_a,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1119) >= 3;
        },
        5000);
    require(squads_a->admission_face()->size() == 0,
            "missing-credential enters must not mint credentials");
    require(cell_a.cell->squad_credentials_ingested() == 0,
            "no credential may arrive with the Base absent");

    egress_a->stop();
    cell_a.stop();
    world_a.stop();

    // ---- Stack B: full chain (issue -> push-down -> enter consume) plus
    // the reuse / roster-changed / base-declines wire negatives ----
    world_app::WorldAppConfig world_b_config;
    world_b_config.worldId = 46;
    world_b_config.host = "127.0.0.1";
    world_b_config.m1Port = 0;
    world_b_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    world_b_config.squadValidationBasePeer = "base-squad-46";
    world_app::WorldApp world_b(world_b_config);
    world_b.start();
    require(world_b.m1Link().listenPort() != 0, "world B M1 link did not listen");

    cell_test::CellHost cell_b;
    cell_b.config = world_b_config;
    cell_b.config.cellId = 23;
    cell_b.config.squadCredentialsViaBase = true;
    require(cell_b.start(world_b.m1Link().listenPort(), 23, 0, &world_b.m1Link()),
            "cell B host started");
    cell_b.set_world_link(&world_b.m1Link());
    cell_b.pump_until_registered();
    auto* squads_b = cell_b.squads();
    require(squads_b != nullptr, "squad service not hosted on cell B");

    // Production Base squad stack: dumb-pipe link (batch 1) + eligibility
    // stamp + issuance orchestration (batch 3) over the profile store.
    base::WorldSquadClientConfig squad_b_config;
    squad_b_config.world_host = "127.0.0.1";
    squad_b_config.world_port = world_b.m1Link().listenPort();
    squad_b_config.base_id = 46;
    squad_b_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto squad_link_b = base::makeWorldSquadClient(std::move(squad_b_config));
    require(squad_link_b->start(), "base squad link B did not start");
    base::SquadValidationServiceConfig svc_b_config;
    svc_b_config.base_id = 46;
    base::SquadValidationService squad_service_b(*squad_link_b, squad_view,
                                                svc_b_config);

    gateway::M1EgressConfig egress_b_config;
    egress_b_config.host = "127.0.0.1";
    egress_b_config.port = world_b.m1Link().listenPort();
    egress_b_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto egress_b = gateway::makeM1Egress(std::move(egress_b_config));
    require(egress_b->start(), "gateway M1 egress B did not start");
    egress_b->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t /*gateway_id*/,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });

    // Test-thread pump: the gateway egress + the Base squad link (the World
    // and cell pump on their own kernel threads).
    const auto pump_until_b = [&](auto&& done, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                const auto svc = squad_service_b.counters();
                std::cerr << "diag B: relay in=" << world_b.m1Link().squadRelayValidationsIn()
                          << " replies=" << world_b.m1Link().squadRelayRepliesIn()
                          << " creds=" << world_b.m1Link().squadRelayCredentialsIn()
                          << " drops=" << world_b.m1Link().squadRelayDrops()
                          << " | cell sent=" << cell_b.cell->squad_validations_sent()
                          << " ingested=" << cell_b.cell->squad_credentials_ingested()
                          << " | base 972in=" << svc.validations_in
                          << " 973out=" << svc.accepted_out
                          << " rej=" << svc.rejections_out
                          << " badroster=" << svc.bad_rosters
                          << " 974out=" << svc.capacity_requests_out
                          << " 975in=" << svc.grants_in
                          << " 975rej=" << svc.grants_rejected
                          << " 975exp=" << svc.grants_expired
                          << " 975unk=" << svc.grants_unknown
                          << " 976out=" << svc.credentials_out
                          << " sendfail=" << svc.send_failures
                          << std::endl;
                throw std::runtime_error("stack B pump deadline exceeded");
            }
            const auto now = now_ms();
            egress_b->pump(now);
            squad_link_b->pump(now);
            std::this_thread::sleep_for(10ms);
        }
        const auto now = now_ms();
        egress_b->pump(now);
        squad_link_b->pump(now);
    };
    const auto squad_acks_b = [&](std::uint64_t party, std::int32_t op_want,
                                  std::int32_t want_code) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::SQUAD_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
            if (decoded.op == op_want && decoded.code == want_code &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };
    const auto enter_b = [&](std::uint64_t session_id, std::uint64_t party) {
        protocol::SquadEnter enter_msg;
        enter_msg.partyId = party;
        require(egress_b->forwardIntent(
                    session_id, protocol::MessageCodec::encode(enter_msg, session_id)),
                "squad B enter refused");
    };
    const auto leave_b = [&](std::uint64_t session_id, std::uint64_t party) {
        protocol::PartyLeaveRequest leave_msg;
        leave_msg.partyId = party;
        require(egress_b->forwardIntent(
                    session_id, protocol::MessageCodec::encode(leave_msg, session_id)),
                "squad B leave refused");
    };
    const auto party_acks_b = [&](std::uint64_t party, std::int32_t op_want,
                                  std::int32_t want_code) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::PARTY_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
            if (decoded.op == op_want && decoded.code == want_code &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };

    const std::vector<std::pair<std::uint64_t, std::uint64_t>> roster_b{
        {9101, 210}, {9102, 211}, {9103, 212}};
    for (const auto [session_id, player_id] : roster_b) {
        require(base.store->adoptPlayer(player_id, "", session_id, 12, 46),
                "base adopt B failed");
        protocol::CellCreateEntity spawn;
        spawn.entityId = player_id;
        spawn.entityType = protocol::EntityType::PLAYER;
        spawn.spaceId = 0;
        require(egress_b->forwardIntent(
                    session_id, protocol::MessageCodec::encode(spawn, session_id)),
                "spawn B intent refused");
    }
    pump_until_b([&] { return egress_b->worldConnected(); }, 5000);

    require(egress_b->forwardIntent(
                9101,
                protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9101)),
            "party B create refused");
    std::uint64_t party_b = 0;
    pump_until_b(
        [&] {
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id != 9101) continue;
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    decoded.code == 0)
                    party_b = decoded.partyId;
            }
            return party_b != 0;
        },
        5000);
    for (const auto session_id : {9102u, 9103u}) {
        protocol::PartyJoinRequest join;
        join.partyId = party_b;
        require(egress_b->forwardIntent(
                    session_id, protocol::MessageCodec::encode(join, session_id)),
                "party B join refused");
    }
    pump_until_b(
        [&] {
            std::size_t joins = 0;
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_JOIN) &&
                    decoded.code == 0)
                    ++joins;
            }
            return joins >= 2;
        },
        5000);

    std::cout << "  .. B: launch + credentials land" << std::endl;
    protocol::SquadLaunch launch_b;
    launch_b.partyId = party_b;
    require(egress_b->forwardIntent(
                9101, protocol::MessageCodec::encode(launch_b, 9101)),
            "squad B launch refused");
    // Full chain: 972 -> Base eligibility stamp -> 973/974 -> World capacity
    // 975 -> Base 976 x3 -> World relay route-back -> cell ingest.
    pump_until_b([&] { return cell_b.cell->squad_credentials_ingested() >= 3; }, 10000);
    require(squads_b->admission_face()->size() == 3, "wire credentials not ingested");
    require(world_b.m1Link().squadRelayValidationsIn() == 1 &&
                world_b.m1Link().squadRelayRepliesIn() == 1 &&
                world_b.m1Link().squadRelayCredentialsIn() == 3 &&
                world_b.m1Link().squadRelayDrops() == 0,
            "relay counters drifted on the happy chain");

    std::cout << "  .. B: enter consumes wire credentials" << std::endl;
    // Leader + member B consume their wire credentials on entry.
    enter_b(9101, party_b);
    enter_b(9102, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                0) >= 2;
        },
        5000);

    // 1122 reuse: the consumed credential replays.
    enter_b(9101, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1122) >= 1;
        },
        5000);

    std::cout << "  .. B: wire leave rearms the single-consumption right" << std::endl;
    // Wire leave (contract 977): the roster member leaves the instance and the
    // ack rides the PARTY_RESULT op=4 face. Leaving is the D11 re-arm — the
    // single-consumption right is restored within the validity period, so the
    // re-enter is Ok again and exactly one more replay hits 1122. Deterministic
    // negatives on the same stack: a roster member who never entered is 1117;
    // an unknown party is 1108. (The party-member-but-not-admission-roster
    // 1109 runs after the late joiner exists, further down.)
    leave_b(9102, party_b);
    pump_until_b(
        [&] {
            return party_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::PARTY_LEAVE),
                                0) >= 1;
        },
        5000);
    enter_b(9102, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                0) >= 1;
        },
        5000);
    enter_b(9102, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1122) >= 1;
        },
        5000);
    leave_b(9103, party_b);
    pump_until_b(
        [&] {
            return party_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::PARTY_LEAVE),
                                1117) >= 1;
        },
        5000);
    leave_b(9101, 99999);
    pump_until_b(
        [&] {
            return party_acks_b(99999,
                                static_cast<std::int32_t>(protocol::SquadOp::PARTY_LEAVE),
                                1108) >= 1;
        },
        5000);

    std::cout << "  .. B: late join -> 1123 / 1119" << std::endl;
    // Late joiner grows the party past the launch snapshot: member C still
    // holds an unconsumed wire credential, but eligibility changed.
    require(base.store->adoptPlayer(213, "", 9104, 12, 46), "late adopt failed");
    {
        protocol::CellCreateEntity spawn;
        spawn.entityId = 213;
        spawn.entityType = protocol::EntityType::PLAYER;
        spawn.spaceId = 0;
        require(egress_b->forwardIntent(9104,
                                        protocol::MessageCodec::encode(spawn, 9104)),
                "late spawn intent refused");
        protocol::PartyJoinRequest join;
        join.partyId = party_b;
        require(egress_b->forwardIntent(9104,
                                        protocol::MessageCodec::encode(join, 9104)),
                "late join refused");
    }
    pump_until_b(
        [&] {
            std::size_t joins = 0;
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_JOIN) &&
                    decoded.code == 0)
                    ++joins;
            }
            return joins >= 3;  // two launch-roster joins + the late join
        },
        5000);
    enter_b(9103, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1123) >= 1;
        },
        5000);
    // The late joiner itself has no credential at all: 1119 is deterministic
    // here (the validation snapshot closed with 973; the reroute does not
    // re-validate mid-instance — retry belongs to a later batch).
    enter_b(9104, party_b);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1119) >= 1;
        },
        5000);
    // The late joiner is on the party but not on the admission roster: the
    // wire leave rejects 1109 (no rearm, no instance touch).
    leave_b(9104, party_b);
    pump_until_b(
        [&] {
            return party_acks_b(party_b,
                                static_cast<std::int32_t>(protocol::SquadOp::PARTY_LEAVE),
                                1109) >= 1;
        },
        5000);

    std::cout << "  .. B: base declines (missing profile)" << std::endl;
    // Second instance on the same stack: member 401 has no profile on the
    // Base -> the 973 verdict is a real wire rejection (code 1), counted on
    // the cell; no credential ever lands, enters stay 1119.
    require(base.store->adoptPlayer(400, "", 9301, 12, 46), "adopt 400 failed");
    {
        protocol::CellCreateEntity spawn;
        spawn.entityId = 400;
        spawn.entityType = protocol::EntityType::PLAYER;
        spawn.spaceId = 0;
        require(egress_b->forwardIntent(9301,
                                        protocol::MessageCodec::encode(spawn, 9301)),
                "spawn 400 intent refused");
        protocol::CellCreateEntity spawn_ghost;
        spawn_ghost.entityId = 401;  // never adopted: the missing-profile member
        spawn_ghost.entityType = protocol::EntityType::PLAYER;
        spawn_ghost.spaceId = 0;
        require(egress_b->forwardIntent(9302,
                                        protocol::MessageCodec::encode(spawn_ghost, 9302)),
                "spawn 401 intent refused");
        protocol::PartyCreateRequest create;
        require(egress_b->forwardIntent(9301,
                                        protocol::MessageCodec::encode(create, 9301)),
                "party 2 create refused");
    }
    std::uint64_t party_b2 = 0;
    pump_until_b(
        [&] {
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id != 9301) continue;
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    decoded.code == 0)
                    party_b2 = decoded.partyId;
            }
            return party_b2 != 0;
        },
        5000);
    {
        protocol::PartyJoinRequest join;
        join.partyId = party_b2;
        require(egress_b->forwardIntent(9302,
                                        protocol::MessageCodec::encode(join, 9302)),
                "party 2 join refused");
    }
    pump_until_b(
        [&] {
            std::size_t joins = 0;
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id == 9302) ++joins;
            }
            return joins >= 1;
        },
        5000);
    {
        protocol::SquadLaunch launch_b2;
        launch_b2.partyId = party_b2;
        require(egress_b->forwardIntent(9301,
                                        protocol::MessageCodec::encode(launch_b2, 9301)),
                "squad B2 launch refused");
    }
    pump_until_b([&] { return cell_b.cell->squad_validation_rejections() >= 1; }, 10000);
    enter_b(9301, party_b2);
    pump_until_b(
        [&] {
            return squad_acks_b(party_b2,
                                static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER),
                                1119) >= 1;
        },
        5000);
    require(cell_b.cell->squad_credentials_ingested() == 3,
            "declined roster must not mint credentials");

    egress_b->stop();
    squad_link_b->stop();
    cell_b.stop();
    world_b.stop();

    // ---- Stack C: 1120 expired (short grant window) ----
    world_app::WorldAppConfig world_c_config;
    world_c_config.worldId = 47;
    world_c_config.host = "127.0.0.1";
    world_c_config.m1Port = 0;
    world_c_config.m1RouteJson = APOLLO_TEST_ROUTE_JSON;
    world_c_config.squadValidationBasePeer = "base-squad-47";
    world_c_config.squadGrantWindowMs = 500;  // short window: credentials expire fast
    world_app::WorldApp world_c(world_c_config);
    world_c.start();
    require(world_c.m1Link().listenPort() != 0, "world C M1 link did not listen");

    cell_test::CellHost cell_c;
    cell_c.config = world_c_config;
    cell_c.config.cellId = 24;
    cell_c.config.squadCredentialsViaBase = true;
    require(cell_c.start(world_c.m1Link().listenPort(), 24, 0, &world_c.m1Link()),
            "cell C host started");
    cell_c.set_world_link(&world_c.m1Link());
    cell_c.pump_until_registered();

    base::WorldSquadClientConfig squad_c_config;
    squad_c_config.world_host = "127.0.0.1";
    squad_c_config.world_port = world_c.m1Link().listenPort();
    squad_c_config.base_id = 47;
    squad_c_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto squad_link_c = base::makeWorldSquadClient(std::move(squad_c_config));
    require(squad_link_c->start(), "base squad link C did not start");
    base::SquadValidationServiceConfig svc_c_config;
    svc_c_config.base_id = 47;
    base::SquadValidationService squad_service_c(*squad_link_c, squad_view,
                                                svc_c_config);

    gateway::M1EgressConfig egress_c_config;
    egress_c_config.host = "127.0.0.1";
    egress_c_config.port = world_c.m1Link().listenPort();
    egress_c_config.route_json = APOLLO_TEST_ROUTE_JSON;
    auto egress_c = gateway::makeM1Egress(std::move(egress_c_config));
    require(egress_c->start(), "gateway M1 egress C did not start");
    egress_c->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t /*gateway_id*/,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });

    const auto pump_until_c = [&](auto&& done, int timeout_ms) {
        const auto deadline = std::chrono::steady_clock::now() +
            std::chrono::milliseconds(timeout_ms);
        while (!done()) {
            if (std::chrono::steady_clock::now() > deadline) {
                throw std::runtime_error("stack C pump deadline exceeded");
            }
            const auto now = now_ms();
            egress_c->pump(now);
            squad_link_c->pump(now);
            std::this_thread::sleep_for(10ms);
        }
        const auto now = now_ms();
        egress_c->pump(now);
        squad_link_c->pump(now);
    };
    const auto enter_acks_c = [&](std::uint64_t party, std::int32_t want_code) {
        std::size_t n = 0;
        for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                 protocol::MessageType::SQUAD_RESULT))) {
            const auto decoded =
                protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
            if (decoded.op ==
                    static_cast<std::int32_t>(protocol::SquadOp::SQUAD_ENTER) &&
                decoded.code == want_code &&
                decoded.partyId == static_cast<std::int64_t>(party))
                ++n;
        }
        return n;
    };

    const std::vector<std::pair<std::uint64_t, std::uint64_t>> roster_c{
        {9201, 300}, {9202, 301}};
    for (const auto [session_id, player_id] : roster_c) {
        require(base.store->adoptPlayer(player_id, "", session_id, 12, 47),
                "base adopt C failed");
        protocol::CellCreateEntity spawn;
        spawn.entityId = player_id;
        spawn.entityType = protocol::EntityType::PLAYER;
        spawn.spaceId = 0;
        require(egress_c->forwardIntent(
                    session_id, protocol::MessageCodec::encode(spawn, session_id)),
                "spawn C intent refused");
    }
    pump_until_c([&] { return egress_c->worldConnected(); }, 5000);

    require(egress_c->forwardIntent(
                9201,
                protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9201)),
            "party C create refused");
    std::uint64_t party_c = 0;
    pump_until_c(
        [&] {
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id != 9201) continue;
                const auto decoded =
                    protocol::MessageCodec::decodeBody<protocol::PartyResult>(frame.body);
                if (decoded.op ==
                        static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                    decoded.code == 0)
                    party_c = decoded.partyId;
            }
            return party_c != 0;
        },
        5000);
    {
        protocol::PartyJoinRequest join;
        join.partyId = party_c;
        require(egress_c->forwardIntent(9202,
                                        protocol::MessageCodec::encode(join, 9202)),
                "party C join refused");
    }
    pump_until_c(
        [&] {
            std::size_t joins = 0;
            for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                     protocol::MessageType::PARTY_RESULT))) {
                if (frame.session_id == 9202) ++joins;
            }
            return joins >= 1;
        },
        5000);

    std::cout << "  .. C: short window -> 1120 expired" << std::endl;
    protocol::SquadLaunch launch_c;
    launch_c.partyId = party_c;
    require(egress_c->forwardIntent(9201,
                                    protocol::MessageCodec::encode(launch_c, 9201)),
            "squad C launch refused");
    pump_until_c([&] { return cell_c.cell->squad_credentials_ingested() >= 2; }, 10000);

    // Outlive the 500ms grant window; the wire credentials go stale on the
    // books — entry is rejected without spending them (expiry semantics).
    std::this_thread::sleep_for(800ms);
    for (const auto session_id : {9201u, 9202u}) {
        protocol::SquadEnter enter;
        enter.partyId = party_c;
        require(egress_c->forwardIntent(
                    session_id, protocol::MessageCodec::encode(enter, session_id)),
                "squad C enter refused");
    }
    pump_until_c([&] { return enter_acks_c(party_c, 1120) >= 2; }, 5000);

    egress_c->stop();
    squad_link_c->stop();
    cell_c.stop();
    world_c.stop();
}

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: squad wire e2e requires POSIX TCP\n";
    return 0;
#else
    try {
        squad_wire_e2e();
        squad_credential_via_base_e2e();
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "Squad wire e2e passed\n";
    return 0;
#endif
}
