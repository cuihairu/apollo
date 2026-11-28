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

int main() {
#if defined(_WIN32)
    std::cout << "SKIP: squad wire e2e requires POSIX TCP\n";
    return 0;
#else
    try {
        squad_wire_e2e();
    } catch (const std::exception& ex) {
        std::cerr << "FAIL: " << ex.what() << '\n';
        return 1;
    }
    std::cout << "Squad wire e2e passed\n";
    return 0;
#endif
}
