// Update-continuity acceptance: a real World plus control link, Gateway egress, and real client TCP.
// The Lua case verifies that instances keep running during a healthy-module swap and that the
// original connection/session continues to be used; authentication uses only the Gateway
// prototype entry point and does not cover production Login or cross-Gateway recovery.
// The C++ case verifies drain, internal link reestablishment, a bounded unsent queue, and
// recovery of new instance allocation; it does not claim the old Instance survives across
// processes. Assertions rely on protocol replies and frames actually received by the client.
#include "world_app/world_app.hpp"
#include "world_app/m1_link_server.hpp"
#include "cell_host.hpp"
#include "gateway/m1_egress.hpp"
#include "gateway/gateway_server.hpp"
#include "apollo/net/link/frame.hpp"
#include "apollo/net/link/link_manager.hpp"
#include "apollo/net/link/route_json.hpp"
#include "apollo/net/wire/contract_wire.hpp"
#include "apollo_contract.h"
#include "apollo/protocol/codec.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <stdexcept>
#include <thread>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <arpa/inet.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace {
namespace link = apollo::net::link;
namespace wire = apollo::net::wire;
namespace protocol = apollo::protocol;
using namespace std::chrono_literals;
using world_app::WorldApp;
using world_app::WorldAppConfig;
using apollo::contract::gen::MsgId;

int g_failures = 0;

#define TEST_ASSERT(cond, msg)                                                     \
    do {                                                                           \
        if (!(cond)) {                                                             \
            std::cout << "FAIL: " << (msg) << " (" << #cond << ") at "             \
                      << __LINE__ << std::endl;                                    \
            ++g_failures;                                                          \
            return false;                                                          \
        }                                                                          \
    } while (0)

constexpr std::uint16_t id_of(MsgId id) { return static_cast<std::uint16_t>(id); }
constexpr std::uint16_t kRolloutRequestId = id_of(MsgId::module_rollout_request);
constexpr std::uint16_t kRolloutReplyId = id_of(MsgId::module_rollout_reply);
constexpr std::uint16_t kDrainRequestId = id_of(MsgId::world_drain_request);
constexpr std::uint16_t kDrainReplyId = id_of(MsgId::world_drain_reply);
const char* kRouteJson = APOLLO_TEST_ROUTE_JSON;
// Healthy module (zero faults in the observation window): onTick spin + smoke true.
const char* kModuleGood =
    "return { onTick = function() end, smoke = function() return true end }";

std::uint64_t now_ms() {
    return static_cast<std::uint64_t>(
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch())
            .count());
}

struct TemporaryDirectory {
    std::filesystem::path path = std::filesystem::temp_directory_path() /
        ("apollo-update-continuity-" +
         std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    ~TemporaryDirectory() {
        std::error_code ec;
        std::filesystem::remove_all(path, ec);
    }
};

// Client frames received (session id + protocol type + raw body), the source of truth for downlink assertions.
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

private:
    std::vector<DeliveredFrame> frames_;
};

// pump_until: pump the egress one beat + poll the predicate (tag is only for timeout attribution).
template <typename Pred>
void pump_until(gateway::M1Egress& egress, Pred&& done, int timeout_ms,
                const char* tag) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (!done()) {
        if (std::chrono::steady_clock::now() > deadline) {
            throw std::runtime_error(std::string("pump_until deadline exceeded: ")
                                     + tag);
        }
        egress.pump(now_ms());
        std::this_thread::sleep_for(10ms);
    }
    egress.pump(now_ms());
}

// Take the latest SQUAD_RESULT code for the given session and op (never seen = -1).
std::int32_t last_squad_result_code(ClientFace& clients, std::uint64_t session_id,
                                    std::int32_t op) {
    std::int32_t code = -1;
    for (const auto& frame : clients.take(
                 static_cast<std::uint16_t>(protocol::MessageType::SQUAD_RESULT))) {
        if (frame.session_id != session_id) continue;
        const auto decoded =
            protocol::MessageCodec::decodeBody<protocol::SquadResult>(frame.body);
        if (decoded.op == op) code = decoded.code;
    }
    return code;
}

protocol::CellCreateEntity make_player_spawn(std::uint64_t player_id) {
    protocol::CellCreateEntity msg;
    msg.entityId = player_id;  // P0-2: player identity = entity id of the create request
    msg.entityType = protocol::EntityType::PLAYER;
    msg.spaceId = 0;  // default scene
    return msg;
}

// Create session entities + create party + join + launch instance (leader = first in roster); returns party_id.
std::uint64_t spawn_and_launch(
    gateway::M1Egress& egress, ClientFace& clients,
    const std::vector<std::pair<std::uint64_t, std::uint64_t>>& roster) {
    for (const auto [session_id, player_id] : roster) {
        const auto frame =
            protocol::MessageCodec::encode(make_player_spawn(player_id), session_id);
        if (!egress.forwardIntent(session_id, frame)) {
            throw std::runtime_error("spawn intent refused");
        }
    }
    const auto leader_session = roster.front().first;
    if (!egress.forwardIntent(leader_session,
                              protocol::MessageCodec::encode(protocol::PartyCreateRequest{},
                                                             leader_session))) {
        throw std::runtime_error("party create refused");
    }
    protocol::PartyResult created{};
    pump_until(egress,
               [&] {
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::PARTY_RESULT))) {
                       if (frame.session_id != leader_session) continue;
                       created = protocol::MessageCodec::decodeBody<protocol::PartyResult>(
                           frame.body);
                   }
                   return created.op ==
                              static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                          created.code == 0;
               },
               5000, "party-create-result");
    if (created.partyId == 0) throw std::runtime_error("party id not allocated");
    for (std::size_t i = 1; i < roster.size(); ++i) {
        protocol::PartyJoinRequest join;
        join.partyId = created.partyId;
        if (!egress.forwardIntent(roster[i].first,
                                  protocol::MessageCodec::encode(join,
                                                                 roster[i].first))) {
            throw std::runtime_error("party join refused");
        }
    }
    protocol::SquadLaunch launch;
    launch.partyId = created.partyId;
    if (!egress.forwardIntent(leader_session,
                              protocol::MessageCodec::encode(launch, leader_session))) {
        throw std::runtime_error("squad launch refused");
    }
    return created.partyId;
}

// Advance the instance to Running (all three consecutive-id roster members enter + leader starts); returns the monster list.
std::vector<std::uint64_t> start_and_collect_monsters(gateway::M1Egress& egress,
                                                      ClientFace& clients,
                                                      std::uint64_t party_id,
                                                      std::uint64_t leader_session) {
    for (const auto session :
         {leader_session, leader_session + 1, leader_session + 2}) {
        protocol::SquadEnter enter;
        enter.partyId = party_id;
        if (!egress.forwardIntent(session,
                                  protocol::MessageCodec::encode(enter, session))) {
            throw std::runtime_error("squad enter refused");
        }
    }
    protocol::SquadStart start;
    start.partyId = party_id;
    if (!egress.forwardIntent(leader_session,
                              protocol::MessageCodec::encode(start, leader_session))) {
        throw std::runtime_error("squad start refused");
    }
    std::vector<DeliveredFrame> running;
    pump_until(egress,
               [&] {
                   running.clear();
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(
                               frame.body);
                       if (decoded.partyId == party_id && decoded.phase == 3 &&
                           !decoded.monsters.empty()) {
                           running.push_back(frame);
                       }
                   }
                   return !running.empty();
               },
               5000, "running-state");
    return protocol::MessageCodec::decodeBody<protocol::SquadState>(running.front().body)
        .monsters;
}

// Kill one monster and wait for the SQUAD_KILL code 0 reply.
void kill_monster(gateway::M1Egress& egress, ClientFace& clients,
                  std::uint64_t party_id, std::uint64_t leader_session,
                  std::uint64_t monster_id) {
    protocol::SquadKill kill;
    kill.partyId = party_id;
    kill.monsterEntityId = monster_id;
    if (!egress.forwardIntent(leader_session,
                              protocol::MessageCodec::encode(kill, leader_session))) {
        throw std::runtime_error("squad kill refused");
    }
    pump_until(egress,
               [&] {
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_RESULT))) {
                       const auto decoded =
                            protocol::MessageCodec::decodeBody<protocol::SquadResult>(
                               frame.body);
                       if (decoded.op ==
                               static_cast<std::int32_t>(protocol::SquadOp::SQUAD_KILL) &&
                           decoded.code == 0 && decoded.partyId == party_id) {
                           return true;
                       }
                   }
                   return false;
               },
               5000, "kill-ack");
}

// ---------- ops side (fleetctl projection): 952/953 module rollout + 956/957 drain ----------

struct RolloutReply {
    bool ok = false;
    std::int32_t state = -1;
    std::uint64_t version = 0;
    std::string detail;
};

struct DrainReply {
    bool ok = false;
    std::int32_t state = -1;
    std::uint64_t active = 0;
    std::string detail;
};

std::mutex g_replies_mutex;
std::map<std::uint64_t, RolloutReply>* g_rollout_replies = nullptr;
std::map<std::uint64_t, DrainReply>* g_drain_replies = nullptr;

struct OpsEnd {
    std::unique_ptr<link::RouteTable> table;
    std::unique_ptr<link::LinkManager> manager;

    bool start(std::uint16_t port) {
        table = std::make_unique<link::RouteTable>();
        std::ifstream in(kRouteJson, std::ios::binary);
        if (!in) {
            return false;
        }
        std::ostringstream buffer;
        buffer << in.rdbuf();
        if (!link::load_route_table_json(buffer.str(), *table)) {
            return false;
        }
        link::LinkManagerConfig mc;
        mc.self_name = "fleetctl";
        mc.route_version = link::route_version_from_hash(table->schema_hash());
        manager = std::make_unique<link::LinkManager>(mc);

        link::EndpointConfig ep;
        ep.name = "world";
        ep.host = "127.0.0.1";
        ep.port = port;
        ep.role = link::EndpointRole::kActive;
        if (!manager->add_endpoint(ep)) {
            return false;
        }
        auto& dispatcher = manager->link("world")->dispatcher();
        dispatcher.set_route_table(table.get());
        dispatcher.allow_domain("internal");
        dispatcher.set_handler(kRolloutReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kRolloutReplyId, data,
                                                             size, fields)
                                       || fields.size() != 7) {
                                       return;
                                   }
                                   RolloutReply r;
                                   r.ok = fields[2].integer != 0;
                                   r.state =
                                       static_cast<std::int32_t>(fields[3].integer);
                                   r.version =
                                       static_cast<std::uint64_t>(fields[5].integer);
                                   r.detail = fields[6].text;
                                   const auto request_id =
                                       static_cast<std::uint64_t>(fields[0].integer);
                                   std::lock_guard<std::mutex> lock(g_replies_mutex);
                                   if (g_rollout_replies != nullptr) {
                                       (*g_rollout_replies)[request_id] = std::move(r);
                                   }
                               });
        dispatcher.set_handler(kDrainReplyId,
                               [](std::uint16_t, const std::uint8_t* data,
                                  std::size_t size) {
                                   std::vector<wire::FieldValue> fields;
                                   if (!wire::decode_payload(kDrainReplyId, data, size,
                                                             fields)
                                       || fields.size() != 6) {
                                       return;
                                   }
                                   DrainReply r;
                                   r.ok = fields[2].integer != 0;
                                   r.state =
                                       static_cast<std::int32_t>(fields[3].integer);
                                   r.active =
                                       static_cast<std::uint64_t>(fields[4].integer);
                                   r.detail = fields[5].text;
                                   const auto request_id =
                                       static_cast<std::uint64_t>(fields[0].integer);
                                   std::lock_guard<std::mutex> lock(g_replies_mutex);
                                   if (g_drain_replies != nullptr) {
                                       (*g_drain_replies)[request_id] = std::move(r);
                                   }
                               });
        return true;
    }

    void pump() { manager->pump(now_ms()); }

    bool up() { return manager->link("world")->state() == link::LinkState::kUp; }

    // 952 raw uplink frame (8-field order: request_id/op/name/version/deps/source/
    // observe_ticks/fault_threshold).
    bool send_rollout(std::uint64_t request_id, std::int32_t op,
                      const std::string& name, std::uint64_t version,
                      const std::string& source, std::uint64_t observe_ticks,
                      std::uint64_t fault_threshold) {
        std::vector<wire::FieldValue> f(8);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = op;
        f[2].text = name;
        f[3].integer = static_cast<std::int64_t>(version);
        f[4].text = "";
        f[5].text = source;
        f[6].integer = static_cast<std::int64_t>(observe_ticks);
        f[7].integer = static_cast<std::int64_t>(fault_threshold);
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kRolloutRequestId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kRolloutRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }

    bool send_drain(std::uint64_t request_id, std::int32_t op, std::int64_t deadline_s) {
        std::vector<wire::FieldValue> f(3);
        f[0].integer = static_cast<std::int64_t>(request_id);
        f[1].integer = op;
        f[2].integer = deadline_s;
        std::vector<std::uint8_t> payload;
        if (!wire::encode_payload(kDrainRequestId, f, payload)) {
            return false;
        }
        return manager->link("world")
                   ->send(kDrainRequestId, payload.data(), payload.size(),
                          link::SendClass::kReliable)
               == link::SendCode::kAccepted;
    }
};

// 953 wait (pump both intent link and control link: the 952 acceptance reply travels the
// ops control link, so the egress pump is still required — egress redial/heartbeat and ops
// dispatch each consume their own beats).
bool wait_rollout_reply(gateway::M1Egress& egress, OpsEnd& ops,
                        std::uint64_t request_id, RolloutReply& out,
                        int timeout_ms = 5000) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        egress.pump(now_ms());
        ops.pump();
        {
            std::lock_guard<std::mutex> lock(g_replies_mutex);
            const auto it = g_rollout_replies->find(request_id);
            if (it != g_rollout_replies->end()) {
                out = it->second;
                return true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

// 956 one-shot send + 957 wait (correlated by request_id; the server-side gameLoop pumps itself, this thread pumps the client).
bool drain_roundtrip(OpsEnd& ops, std::uint64_t request_id, std::int32_t op,
                     std::int64_t deadline_s, DrainReply& out, int timeout_ms = 5000) {
    if (!ops.send_drain(request_id, op, deadline_s)) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        ops.pump();
        {
            std::lock_guard<std::mutex> lock(g_replies_mutex);
            const auto it = g_drain_replies->find(request_id);
            if (it != g_drain_replies->end()) {
                out = it->second;
                return true;
            }
        }
        std::this_thread::sleep_for(10ms);
    }
    return false;
}

// Poll status until the drained (2) terminal state.
bool poll_drained(OpsEnd& ops, std::uint64_t request_id, DrainReply& out,
                  int timeout_ms = 8000) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (!drain_roundtrip(ops, request_id, 2, 0, out)) {
            return false;
        }
        if (out.state == 2) {
            return true;
        }
        std::this_thread::sleep_for(50ms);
    }
    return false;
}

// Poll rollout status until the desired phase (raw ModuleRollout value).
bool poll_rollout_state(OpsEnd& ops, std::int32_t want_state,
                        std::uint64_t want_version, RolloutReply& out,
                        int timeout_ms = 10000) {
    const auto deadline = std::chrono::steady_clock::now() +
        std::chrono::milliseconds(timeout_ms);
    std::uint64_t id = 900;
    while (std::chrono::steady_clock::now() < deadline) {
        ++id;
        if (!ops.send_rollout(id, 4, "greet", 0, "", 0, 0)) {
            return false;
        }
        const auto wait = std::chrono::steady_clock::now() + 300ms;
        while (std::chrono::steady_clock::now() < wait) {
            ops.pump();
            {
                std::lock_guard<std::mutex> lock(g_replies_mutex);
                const auto it = g_rollout_replies->find(id);
                if (it != g_rollout_replies->end()) {
                    out = it->second;
                    if (out.state == want_state && out.version == want_version) {
                        return true;
                    }
                    break;
                }
            }
            std::this_thread::sleep_for(5ms);
        }
        std::this_thread::sleep_for(20ms);
    }
    return false;
}

// Server shell: WorldApp (port 0 = kernel-assigned; the replacement path re-listens on a fixed
// port). The archive host has moved to base (L19) — the seed parameter is kept for call-site
// compatibility and has no semantics.
struct WorldEnd {
    TemporaryDirectory files;
    WorldAppConfig config;
    std::unique_ptr<WorldApp> world;
    std::unique_ptr<cell_test::CellHost> cell;

    bool start(std::uint32_t world_id, std::uint16_t port = 0, bool seed = true,
               std::uint64_t epoch = 0) {
        config.worldId = world_id;
        config.host = "127.0.0.1";
        config.m1Port = port;
        config.m1RouteJson = kRouteJson;
        config.m1AuthorityEpoch = epoch;
        config.tickRateMs = 20;
        (void)seed;  // archive host moved to base (L19) — the seed surface was removed with the host
        try {
            world = std::make_unique<WorldApp>(config);
            world->start();
        } catch (const std::exception& e) {
            std::cout << "  world start failed: " << e.what() << std::endl;
            return false;
        }
        cell = std::make_unique<cell_test::CellHost>();
        cell->config = config;
        if (!cell->start(world->m1Link().listenPort(), 21)) {
            std::cout << "  cell host start failed" << std::endl;
            return false;
        }
        cell->set_world_link(&world->m1Link());
        cell->pump_until_registered();
        if (!cell->registered()) {
            std::cout << "  cell not registered with world" << std::endl;
            return false;
        }
        return world->m1Link().listenPort() != 0;
    }

    void stop() {
        if (cell) {
            cell->stop();
            cell.reset();
        }
        if (world) {
            world->stop();
            world.reset();
        }
    }

    squad_instance::SquadInstanceService* squads() {
        return cell ? cell->squads() : nullptr;
    }
};

// Dial setup: ops dials the WorldApp M1 endpoint and waits for the link to come up.
bool dial_ops(WorldEnd& server, OpsEnd& ops) {
    if (!ops.start(server.world->m1Link().listenPort())) {
        return false;
    }
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!ops.up()) {
        if (std::chrono::steady_clock::now() > deadline) {
            return false;
        }
        ops.pump();
        std::this_thread::sleep_for(10ms);
    }
    return true;
}

// ---------- Lua update: egress and instance protocol link ----------

bool test_update_continuity_lua_module() {
    std::cout << "Running: test_update_continuity_lua_module..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(52), "world started with M1 port");
    gateway::M1EgressConfig egress_config;
    egress_config.host = "127.0.0.1";
    egress_config.port = server.world->m1Link().listenPort();
    egress_config.route_json = kRouteJson;
    auto egress = gateway::makeM1Egress(std::move(egress_config));
    TEST_ASSERT(egress->start(), "egress started");
    ClientFace clients;
    egress->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });
    std::map<std::uint64_t, DrainReply> drain_replies;
    std::map<std::uint64_t, RolloutReply> rollout_replies;
    g_drain_replies = &drain_replies;
    g_rollout_replies = &rollout_replies;
    OpsEnd ops;
    TEST_ASSERT(dial_ops(server, ops), "ops dialed");

    // Party A launches an instance to Running, establishing the active-instance baseline.
    auto* squads = server.squads();
    TEST_ASSERT(squads != nullptr, "squad service hosted");
    const auto party_a = spawn_and_launch(*egress, clients,
                                          {{9001, 100}, {9002, 101}, {9003, 102}});
    const auto monsters = start_and_collect_monsters(*egress, clients, party_a, 9001);
    TEST_ASSERT(monsters.size() == 3, "host goal wave spawned");
    TEST_ASSERT(egress->worldConnected(), "M1 link up at baseline");

    // prepare: staging sandbox (inactive) — instance liveness is left untouched
    RolloutReply r;
    TEST_ASSERT(ops.send_rollout(11, 1, "greet", 7, kModuleGood, 50, 0),
                "prepare sent");
    TEST_ASSERT(wait_rollout_reply(*egress, ops, 11, r), "prepare reply arrived");
    TEST_ASSERT(r.ok && r.state == 2, "prepare accepted kCanaryPending");

    // commit: observation window opens + module activates — the instance survives the hot swap (active instance is continuous)
    TEST_ASSERT(ops.send_rollout(12, 2, "greet", 7, "", 0, 0), "commit sent");
    TEST_ASSERT(wait_rollout_reply(*egress, ops, 12, r), "commit reply arrived");
    TEST_ASSERT(r.ok && r.state == 3 && r.version == 7,
                "commit accepted kObserving v7");

    // Kill one monster during the observation window (the instance keeps progressing — continuity means more than staying alive, it must still be playable)
    kill_monster(*egress, clients, party_a, 9001, monsters.front());

    // Accept a new party during the observation window (service keeps accepting: party B 9004/300 forms and launches solo)
    const auto party_b = spawn_and_launch(*egress, clients, {{9004, 300}});
    pump_until(*egress,
               [&] {
                   return last_squad_result_code(clients, 9004,
                                                 static_cast<std::int32_t>(
                                                     protocol::SquadOp::SQUAD_LAUNCH)) == 0;
               },
               5000, "launch-b-mid-window");

    // Clear party A's remaining monsters → settle → Destroyed reply reaches everyone (the instance runs its full lifecycle)
    for (std::size_t i = 1; i < monsters.size(); ++i) {
        kill_monster(*egress, clients, party_a, 9001, monsters[i]);
    }
    pump_until(*egress,
               [&] {
                   std::set<std::uint64_t> reached;
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::SQUAD_STATE))) {
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::SquadState>(
                               frame.body);
                       if (decoded.partyId == party_a && decoded.phase == 7) {
                           reached.insert(frame.session_id);
                       }
                   }
                   return reached.size() == 3;
               },
               5000, "destroyed-broadcast");

    // Self-drive the observation window to kPromoted (zero faults in the healthy window — the hot swap converges)
    RolloutReply st;
    TEST_ASSERT(poll_rollout_state(ops, 6, 7, st), "rollout promoted v7");

    // Original session reused without re-login: session 9001 forms a party again without re-entering the map (session→player binding unchanged)
    TEST_ASSERT(egress->forwardIntent(
                    9001, protocol::MessageCodec::encode(protocol::PartyCreateRequest{},
                                                         9001)),
                "party re-create intent accepted");
    protocol::PartyResult recreated{};
    pump_until(*egress,
               [&] {
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::PARTY_RESULT))) {
                       if (frame.session_id != 9001) continue;
                       const auto decoded =
                           protocol::MessageCodec::decodeBody<protocol::PartyResult>(
                               frame.body);
                       if (decoded.op ==
                           static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE)) {
                           recreated = decoded;
                       }
                   }
                   return recreated.code == 0 && recreated.partyId != party_a;
               },
               5000, "party-recreate-same-session");
    TEST_ASSERT(recreated.code == 0, "same session served without re-login");

    // The link is still usable after the update; this case establishes no real client TCP, so it cannot prove client-connection continuity.
    TEST_ASSERT(egress->worldConnected(), "M1 link up after rollout");

    g_drain_replies = nullptr;
    g_rollout_replies = nullptr;
    egress->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

// ---------- process_replace: C++ update path (drain + process replacement) ----------

bool test_update_continuity_process_replace() {
    std::cout << "Running: test_update_continuity_process_replace..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(53), "world #1 started with M1 port");
    const auto port = server.world->m1Link().listenPort();
    gateway::M1EgressConfig egress_config;
    egress_config.host = "127.0.0.1";
    egress_config.port = port;
    egress_config.route_json = kRouteJson;
    auto egress = gateway::makeM1Egress(std::move(egress_config));
    TEST_ASSERT(egress->start(), "egress started");
    ClientFace clients;
    egress->setClientDeliver(
        [&clients](std::uint64_t session_id, std::uint32_t,
                   const std::vector<std::uint8_t>& payload) {
            clients.accept(session_id, payload);
        });
    std::map<std::uint64_t, DrainReply> drain_replies;
    std::map<std::uint64_t, RolloutReply> rollout_replies;
    g_drain_replies = &drain_replies;
    g_rollout_replies = &rollout_replies;
    OpsEnd ops1;
    TEST_ASSERT(dial_ops(server, ops1), "ops #1 dialed");

    // Party C (9001/300) launches an instance and hangs (stuck at the Create phase — never settles naturally)
    const auto party_c = spawn_and_launch(*egress, clients, {{9001, 300}});
    pump_until(*egress,
               [&] {
                   return last_squad_result_code(clients, 9001,
                                                 static_cast<std::int32_t>(
                                                     protocol::SquadOp::SQUAD_LAUNCH)) == 0;
               },
               5000, "launch-c-ok");
    auto* squads = server.squads();

    // Drain (1s deadline): the instance wraps up by design — a forced stop is not continuity but explicit destruction
    DrainReply r;
    TEST_ASSERT(drain_roundtrip(ops1, 101, 1, 1, r), "begin reply arrived");
    TEST_ASSERT(r.ok && r.state == 1, "draining begun");
    TEST_ASSERT(poll_drained(ops1, 102, r), "drained terminal reached");
    TEST_ASSERT(r.detail.find("force-aborted") != std::string::npos,
                "deadline force-stop detail");

    // Process replacement: WorldApp #1 exits (the control link is torn down first, the intent link leaves egress redialing continuously)
    g_drain_replies = nullptr;
    g_rollout_replies = nullptr;
    server.stop();
    std::this_thread::sleep_for(100ms);
    egress->pump(now_ms());
    TEST_ASSERT(!egress->worldConnected(), "M1 link down after replacement gap");

    // Unsent intents are queued during the replacement window. This uses an injected session, so it does not prove real login recovery.
    TEST_ASSERT(egress->forwardIntent(
                    9101, protocol::MessageCodec::encode(make_player_spawn(200), 9101)),
                "spawn intent queued while world down");
    TEST_ASSERT(egress->forwardIntent(
                    9101,
                    protocol::MessageCodec::encode(protocol::PartyCreateRequest{}, 9101)),
                "party create intent queued while world down");
    TEST_ASSERT(!egress->worldConnected(), "still down at queue time");

    // World #2 re-listens on the same port (process-replacement semantics: all state dies with #1, but persisted archive data remains;
    // explicitly bumping the epoch = simulation of each real process minting its own — same-process e2e shares the self-minted value, so it must be injected)
    TEST_ASSERT(server.start(53, port, false, 0xA17E0002),
                "world #2 restarted on same port");
    TEST_ASSERT(server.world->m1Link().listenPort() == port, "same M1 port re-listen");

    // egress redials to reconnect; only queued intents that were never sent are delivered in the new epoch.
    // Requests already sent with an unknown result must not be replayed automatically.
    pump_until(*egress, [&] { return egress->worldConnected(); }, 8000,
               "egress-redial");
    protocol::PartyResult created{};
    pump_until(*egress,
               [&] {
                   for (const auto& frame : clients.take(static_cast<std::uint16_t>(
                            protocol::MessageType::PARTY_RESULT))) {
                       if (frame.session_id != 9101) continue;
                       created = protocol::MessageCodec::decodeBody<protocol::PartyResult>(
                           frame.body);
                   }
                   return created.op ==
                              static_cast<std::int32_t>(protocol::SquadOp::PARTY_CREATE) &&
                          created.code == 0;
               },
               8000, "queued-party-create-reply");
    TEST_ASSERT(created.partyId != 0, "queued intent flushed and served");

    // Drain state does not span processes: the new World is serving (recovery = further evidence of replacement)
    g_drain_replies = &drain_replies;
    OpsEnd ops2;
    TEST_ASSERT(dial_ops(server, ops2), "ops #2 dialed");
    DrainReply s;
    TEST_ASSERT(drain_roundtrip(ops2, 201, 2, 0, s), "status reply #2 arrived");
    TEST_ASSERT(s.ok && s.state == 0, "fresh process is serving again");
    TEST_ASSERT(s.detail == "serving", "serving detail on fresh process");

    // Continuous-acceptance recovery: new instance allocation works as usual (party D launch code 0)
    protocol::SquadLaunch launch_d;
    launch_d.partyId = created.partyId;
    TEST_ASSERT(egress->forwardIntent(
                    9101, protocol::MessageCodec::encode(launch_d, 9101)),
                "launch D intent accepted");
    pump_until(*egress,
               [&] {
                   return last_squad_result_code(clients, 9101,
                                                 static_cast<std::int32_t>(
                                                     protocol::SquadOp::SQUAD_LAUNCH)) == 0;
               },
               5000, "launch-d-ok");

    g_drain_replies = nullptr;
    g_rollout_replies = nullptr;
    egress->stop();
    server.stop();
    std::cout << "  PASSED" << std::endl;
    return true;
}

#if !defined(_WIN32)
// Standalone client socket; a disconnect fails directly, with no automatic reconnect or re-authentication.
class TcpClient {
public:
    ~TcpClient() { if (fd_ >= 0) ::close(fd_); }

    void connect(std::uint16_t port) {
        fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        if (fd_ < 0 || ::connect(fd_, reinterpret_cast<sockaddr*>(&address),
                                  sizeof(address)) != 0) {
            throw std::runtime_error("client connect failed");
        }
    }

    template <typename Message>
    void send(const Message& message, std::uint64_t session = 0) {
        std::vector<std::uint8_t> bytes;
        link::append_frame(bytes, ++sequence_, 0,
                           protocol::MessageCodec::encode(message, session));
        std::size_t offset = 0;
        while (offset < bytes.size()) {
            const auto n = ::send(fd_, bytes.data() + offset, bytes.size() - offset,
                                  MSG_NOSIGNAL);
            if (n < 0 && errno == EINTR) continue;
            if (n <= 0) throw std::runtime_error("existing client socket send failed");
            offset += static_cast<std::size_t>(n);
        }
    }

    template <typename Message, typename Predicate>
    Message wait(protocol::MessageType type, Predicate predicate) {
        const auto deadline = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < deadline) {
            std::uint8_t bytes[8192];
            const auto n = ::recv(fd_, bytes, sizeof(bytes), MSG_DONTWAIT);
            if (n == 0) throw std::runtime_error("existing client TCP connection closed");
            if (n < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
                throw std::runtime_error("client receive failed");
            }
            if (n > 0) {
                auto outcome = parser_.feed(bytes, static_cast<std::size_t>(n));
                if (outcome.fatal) throw std::runtime_error("invalid client frame");
                for (auto& frame : outcome.frames) frames_.push_back(std::move(frame));
            }
            for (auto it = frames_.begin(); it != frames_.end();) {
                const auto header = protocol::MessageCodec::parseHeader(it->payload);
                if (header.type != static_cast<std::uint16_t>(type)) { ++it; continue; }
                const std::vector<std::uint8_t> body(
                    it->payload.begin() + sizeof(protocol::MessageHeader), it->payload.end());
                auto message = protocol::MessageCodec::decodeBody<Message>(body);
                it = frames_.erase(it);
                if (predicate(message)) return message;
            }
            std::this_thread::sleep_for(5ms);
        }
        throw std::runtime_error("client response deadline exceeded: " +
                                 std::to_string(static_cast<int>(type)));
    }

private:
    int fd_ = -1;
    std::uint32_t sequence_ = 0;
    link::FrameParser parser_;
    std::vector<link::Frame> frames_;
};

bool test_lua_update_over_existing_client_tcp() {
    std::cout << "Running: test_lua_update_over_existing_client_tcp..." << std::endl;
    WorldEnd server;
    TEST_ASSERT(server.start(54), "world started");
    gateway::GatewayConfig config;
    config.host = "127.0.0.1";
    config.port = 0;
    config.worldM1Port = server.world->m1Link().listenPort();
    config.worldM1RouteJson = kRouteJson;
    config.sessionTimeoutMs = 60000;
    gateway::GatewayServer gateway(config);
    gateway.start();
    TcpClient client;
    client.connect(gateway.listenPort());
    gateway::SessionID session = 0;
    const auto deadline = std::chrono::steady_clock::now() + 3s;
    while (!session && std::chrono::steady_clock::now() < deadline) {
        for (gateway::SessionID id = 1; id <= 16; ++id) {
            if (gateway.findClientEndpoint(id)) { session = id; break; }
        }
        std::this_thread::sleep_for(5ms);
    }
    TEST_ASSERT(session != 0, "real socket registered");
    // This case initializes the Gateway prototype authentication only once; it does not claim to have verified Login credential recovery.
    TEST_ASSERT(gateway.authenticateSession(session, 100, "test-ticket"),
                "initial gateway authentication");
    client.send(make_player_spawn(100), session);
    client.send(protocol::PartyCreateRequest{}, session);
    const auto party = client.wait<protocol::PartyResult>(
        protocol::MessageType::PARTY_RESULT, [](const auto& r) { return r.code == 0; });
    protocol::SquadLaunch launch;
    launch.partyId = party.partyId;
    client.send(launch, session);
    client.wait<protocol::SquadResult>(protocol::MessageType::SQUAD_RESULT,
        [](const auto& r) { return r.op == static_cast<int>(protocol::SquadOp::SQUAD_LAUNCH)
                                   && r.code == 0; });
    protocol::SquadEnter enter;
    enter.partyId = party.partyId;
    client.send(enter, session);
    protocol::SquadStart start;
    start.partyId = party.partyId;
    client.send(start, session);
    const auto running = client.wait<protocol::SquadState>(protocol::MessageType::SQUAD_STATE,
        [](const auto& state) { return state.phase == 3 && !state.monsters.empty(); });

    std::map<std::uint64_t, RolloutReply> replies;
    g_rollout_replies = &replies;
    OpsEnd ops;
    TEST_ASSERT(dial_ops(server, ops), "ops connected");
    TEST_ASSERT(ops.send_rollout(301, 1, "greet", 7, kModuleGood, 2, 0), "prepare sent");
    auto wait_reply = [&](std::uint64_t id) {
        const auto until = std::chrono::steady_clock::now() + 5s;
        while (std::chrono::steady_clock::now() < until) {
            ops.pump();
            const auto it = replies.find(id);
            if (it != replies.end()) return it->second.ok;
            std::this_thread::sleep_for(5ms);
        }
        return false;
    };
    TEST_ASSERT(wait_reply(301), "prepare succeeded");
    TEST_ASSERT(ops.send_rollout(302, 2, "greet", 7, "", 0, 0), "commit sent");
    TEST_ASSERT(wait_reply(302), "commit succeeded");
    RolloutReply baseline;
    TEST_ASSERT(poll_rollout_state(ops, 6, 7, baseline), "baseline v7 promoted");
    const char* updated = "return { revision = 8, onTick = function() end, "
                          "smoke = function() return true end }";
    TEST_ASSERT(ops.send_rollout(303, 1, "greet", 8, updated, 50, 0),
                "replacement prepared over active baseline");
    TEST_ASSERT(wait_reply(303), "replacement preparation succeeded");
    TEST_ASSERT(ops.send_rollout(304, 2, "greet", 8, "", 0, 0), "replacement commit sent");
    TEST_ASSERT(wait_reply(304), "replacement committed");

    // New TCP connections can join during the update; the old socket completes the instance without reconnecting or re-authenticating.
    TcpClient newcomer;
    newcomer.connect(gateway.listenPort());
    protocol::Ping ping;
    ping.timestamp = 123456;
    newcomer.send(ping);
    newcomer.wait<protocol::Pong>(protocol::MessageType::PONG,
        [](const auto& pong) { return pong.timestamp == 123456; });
    for (const auto monster : running.monsters) {
        protocol::SquadKill kill;
        kill.partyId = party.partyId;
        kill.monsterEntityId = monster;
        client.send(kill, session);
        client.wait<protocol::SquadResult>(protocol::MessageType::SQUAD_RESULT,
            [](const auto& r) { return r.op == static_cast<int>(protocol::SquadOp::SQUAD_KILL)
                                       && r.code == 0; });
    }
    client.wait<protocol::SquadState>(protocol::MessageType::SQUAD_STATE,
        [&](const auto& state) { return state.partyId == party.partyId && state.phase == 7; });
    client.send(ping, session);
    client.wait<protocol::Pong>(protocol::MessageType::PONG,
        [](const auto& pong) { return pong.timestamp == 123456; });
    RolloutReply promoted;
    TEST_ASSERT(poll_rollout_state(ops, 6, 8, promoted), "replacement v8 promoted");
    TEST_ASSERT(gateway.findClientEndpoint(session).has_value(), "original session retained");
    g_rollout_replies = nullptr;
    gateway.stop();
    server.stop();
    return true;
}
#endif

}  // namespace

#if !defined(_WIN32)
int main() {
    int failed = 0;
    if (!test_update_continuity_lua_module()) ++failed;
    if (!test_update_continuity_process_replace()) ++failed;
    if (!test_lua_update_over_existing_client_tcp()) ++failed;
    if (failed == 0) {
        std::cout << "ALL UPDATE CONTINUITY TESTS PASSED" << std::endl;
        return 0;
    }
    std::cerr << failed << " update continuity test(s) failed" << std::endl;
    return 1;
}
#else
int main() {
    std::cout << "update continuity tests: POSIX-only (link TCP base)" << std::endl;
    return 0;
}
#endif
